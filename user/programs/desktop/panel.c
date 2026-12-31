/*
 * panel.c - the Pantheon layout's panel along the top of the screen, as in
 * ByteShell's Pantheon layout.
 *
 *  ( Applications ) ( [o][o][o] 3 v )   ( Fri 4 Dec  15:42 )   v [us] (|) <=> (<) (B) |
 *    ^ launcher       ^ open apps: drop-down ^ calendar         ^  ^   ^    ^   ^   ^  ^ show
 *                                                         tray  |  power  |  sound |   desktop
 *                                                      keyboard layout  network   notifications
 *
 * The right side reads like Windows 10's corner, from the edge inwards:
 * a thin strip that shows the desktop, the notifications bell, the
 * sound, the network, the power button (its pop-over, quick.c, has the
 * brightness, shortcuts and power choices), the keyboard layout (opens
 * Settings > Keyboard) and the tray (tray.c), a chevron whose flyout
 * holds the icons of programs running in the background. Plain white
 * glyphs, each with a pill under the pointer. The sound and network
 * icons are left out when there is no such device.
 *
 * The panel is dark and a little see-through, with a faint line along its
 * bottom. Its buttons have no frame: a rounded "pill" shows under the
 * pointer, and stays while the button's pop-up is open. Right-click
 * anywhere on it for the Layout menu (layout.c).
 *
 * THE OPEN-APPS DROP-DOWN
 * Every window, in the order they opened (the window list, winlist.c -
 * the same list other programs get with WM_LIST_WINDOWS), then the pinned programs that
 * aren't running. Two looks, picked in its header and kept in the
 * settings (layout.window_list): icons and titles, or icons only.
 *   click         switch to it - or minimize it if it is the active one
 *   middle-click  close it
 *   right-click   Switch to / Minimize / New window / Close
 *   keys          arrows, Home/End, Enter, Delete (close), Esc
 * A bar on the left marks the active window; minimized windows' icons
 * are faded.
 */
#include "desktop.h"
#include "lib/time.h"
#include "desktop_prefs.h"
#include "kui/kui.h"              /* KUI_MARK_TRANSFERS: one drawing (K932) */

#define PILL_RADIUS     11
#define WL_W            320
#define WL_HEADER       40
#define WL_ROW          44
#define WL_PINNED_ROW   36
#define WL_CELL_W       52
#define WL_CELL_H       48
#define WL_SECTION      26
#define WL_PAD          6
#define WL_MAX          (MAX_WINDOWS + 16)

/* The panel's colours (ByteShell's Pantheon palette, dark). */
#define PANEL_BACKGROUND    (look.panel)
#define PANEL_EDGE          (look.panel_edge)
#define PILL_BACKGROUND     (look.panel_pill)

enum part { PART_NOTHING, PART_APPS, PART_WINDOWS, PART_CLOCK, PART_TRAY, PART_KEYBOARD,
            PART_POWER, PART_BATTERY, PART_NETWORK, PART_VOLUME, PART_BELL, PART_DESKTOP,
            PART_TRANSFERS };
#define PART_FIRST  PART_APPS
#define PART_LAST   PART_TRANSFERS
#define DESKTOP_W   12          /* the show-desktop strip              */
#define GLYPH_W     30          /* the glyph buttons on the right      */
#define BATTERY_W   34          /* the battery: a little wider          */

static enum part hover, pressed;
static int32_t apps_press_y;    /* Kovalen Look: where the app's name was taken */
/* The press closed this part's own pop-up: its release must not open it
 * again (clicking a button toggles its pop-up). */
static bool pressed_closed_it;

/* ------------------------------------------------------------- shape -- */

/* (shell stage 3) Where the panel is, how thick, locked or not, hidden
 * or not, and the gap to its drop-downs: [panel] in desktop.conf
 * (panel_items.h). drag_size is the thickness while the person drags
 * the inner edge (0 otherwise); it is saved when they let go. */
static struct panel_shape shape = { PANEL_EDGE_TOP, PANEL_HEIGHT_DEFAULT, PANEL_WIDTH_DEFAULT,
                                    true, false, PANEL_GAP_DEFAULT, false };
static int32_t drag_size;
static bool revealed;           /* auto-hide: the pointer brought it out */
static uint64_t hide_at;        /* auto-hide: when it goes again (0: not set) */
static bool drawn_out;          /* auto-hide: out when it was last drawn */
static bool menu_from_panel;    /* the open menu is the panel's right-click one */
#define HIDDEN_STRIP    2       /* auto-hide: the sliver left at the edge */
#define GRIP            4       /* the inner edge that resizes it (unlocked) */
#define HIDE_MS         700     /* auto-hide: how long after the pointer leaves */

static void read_once(void);

static bool vertical(void)
{
    read_once();
    return panel_edge_vertical(shape.edge);
}

static int32_t thickness(void)
{
    read_once();
    return drag_size > 0 ? drag_size : panel_shape_thickness(&shape);
}

/* A side panel wide enough for words: its parts are drawn as along the
 * top (text and all), one under the other. Narrower: icons only. */
static bool wide(void)
{
    return vertical() && thickness() >= PANEL_WIDTH_LABELS;
}

/* The whole panel, out. */
static struct gfx_rect full_rect(void)
{
    int32_t t = thickness();
    switch (shape.edge) {
    case PANEL_EDGE_BOTTOM: return gfx_rect_make(0, desktop.height - t, desktop.width, t);
    case PANEL_EDGE_LEFT:   return gfx_rect_make(0, 0, t, desktop.height);
    case PANEL_EDGE_RIGHT:  return gfx_rect_make(desktop.width - t, 0, t, desktop.height);
    default:                return gfx_rect_make(0, 0, desktop.width, t);
    }
}

/* A drop-down of the panel's, or a menu, is open: an auto-hiding panel
 * stays out under it. */
static bool own_popup_open(void)
{
    switch (popup.kind) {
    case POPUP_LAUNCHER: case POPUP_WINDOWLIST: case POPUP_CALENDAR: case POPUP_QUICK:
    case POPUP_BATTERY: case POPUP_NOTIFY: case POPUP_NETWORK: case POPUP_VOLUME:
    case POPUP_TRAY:
        return true;
    default:
        if (!menu_is_open())
            menu_from_panel = false;
        return menu_from_panel;
    }
}

static bool panel_out(void)
{
    read_once();
    return !shape.autohide || revealed || drag_size > 0 || own_popup_open();
}

struct gfx_rect panel_rect(void)
{
    struct gfx_rect r = full_rect();
    if (panel_out())
        return r;
    switch (shape.edge) {                /* hidden: the sliver at the edge */
    case PANEL_EDGE_BOTTOM: return gfx_rect_make(r.x, r.y + r.h - HIDDEN_STRIP, r.w, HIDDEN_STRIP);
    case PANEL_EDGE_LEFT:   return gfx_rect_make(r.x, r.y, HIDDEN_STRIP, r.h);
    case PANEL_EDGE_RIGHT:  return gfx_rect_make(r.x + r.w - HIDDEN_STRIP, r.y, HIDDEN_STRIP, r.h);
    default:                return gfx_rect_make(r.x, r.y, r.w, HIDDEN_STRIP);
    }
}

/* Where windows go and maximize to: the screen less the panel - all of
 * it when the panel hides itself. */
struct gfx_rect panel_work_area(void)
{
    read_once();
    int32_t t = panel_shape_thickness(&shape), W = desktop.width, H = desktop.height;
    if (shape.autohide)
        return gfx_rect_make(0, 0, W, H);
    switch (shape.edge) {
    case PANEL_EDGE_BOTTOM: return gfx_rect_make(0, 0, W, H - t);
    case PANEL_EDGE_LEFT:   return gfx_rect_make(t, 0, W - t, H);
    case PANEL_EDGE_RIGHT:  return gfx_rect_make(0, 0, W - t, H);
    default:                return gfx_rect_make(0, t, W, H - t);
    }
}

const struct panel_shape *panel_shape_now(void)
{
    read_once();
    return &shape;
}

/* The auto-hiding panel came out or went: redraw where it is. */
static void autohide_settle(void)
{
    bool out = panel_out();
    if (out != drawn_out) {
        drawn_out = out;
        damage(full_rect());
    }
}

/* Every pointer move (main.c), before anything else takes it: touching
 * the panel's edge of the screen brings an auto-hiding panel out; it
 * goes HIDE_MS after the pointer leaves it. */
void panel_autohide_pointer(int32_t x, int32_t y)
{
    if (desktop.layout != LAYOUT_PANTHEON || !shape.autohide)
        return;
    bool at_edge = shape.edge == PANEL_EDGE_TOP ? y <= 0
                 : shape.edge == PANEL_EDGE_BOTTOM ? y >= desktop.height - 1
                 : shape.edge == PANEL_EDGE_LEFT ? x <= 0 : x >= desktop.width - 1;
    if (at_edge || (revealed && gfx_rect_contains(full_rect(), x, y))) {
        revealed = true;
        hide_at = 0;
    } else if (revealed && hide_at == 0) {
        hide_at = desktop.now + HIDE_MS;
    }
    autohide_settle();
}

/* A drop-down `w` x `h` opened from `anchor` (a part of the panel):
 * along the top or the bottom it goes at `x` (the caller's choice, as
 * each drop-down lines up its own way), `gap` px off the panel; at a
 * side it goes beside the panel, level with the top of the part in the
 * upper third of the screen, its bottom in the lower third, else
 * centred on it. Kept on the screen. */
struct gfx_rect panel_flyout(struct gfx_rect anchor, int32_t x, int32_t w, int32_t h)
{
    read_once();
    int32_t t = panel_shape_thickness(&shape), g = shape.gap;
    int32_t W = desktop.width, H = desktop.height, y;
    if (panel_edge_vertical(shape.edge)) {
        x = shape.edge == PANEL_EDGE_LEFT ? t + g : W - t - g - w;
        int32_t mid = anchor.y + anchor.h / 2;
        y = mid < H / 3 ? anchor.y : mid > 2 * H / 3 ? anchor.y + anchor.h - h : mid - h / 2;
        if (y + h > H - 4)
            y = H - 4 - h;
        if (y < 4)
            y = 4;
    } else {
        y = shape.edge == PANEL_EDGE_BOTTOM ? H - t - g - h : t + g;
        if (x + w > W - 4)
            x = W - 4 - w;
        if (x < 4)
            x = 4;
    }
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    return gfx_rect_make(x, y, w, h);
}

/* The tallest a drop-down may be. */
int32_t panel_flyout_room(void)
{
    read_once();
    int32_t room = panel_edge_vertical(shape.edge)
                   ? desktop.height - 8
                   : desktop.height - panel_shape_thickness(&shape) - shape.gap - 4;
    return room > 64 ? room : 64;
}

/* The widest a drop-down may be (K1033): the screen less 4 px each side,
 * and beside a side panel the panel and its gap too, so a wide launcher
 * never covers the panel it opened from. */
int32_t panel_flyout_room_across(void)
{
    read_once();
    int32_t room = panel_edge_vertical(shape.edge)
                   ? desktop.width - panel_shape_thickness(&shape) - shape.gap - 4
                   : desktop.width - 8;
    return room > 64 ? room : 64;
}

/* ------------------------------------------------------------- layout -- */

/* The rounded shape under the pointer: the part's height less 3 px each
 * side along the top (at most 40 px tall on a thick panel); in a side
 * panel, the part itself. */
static struct gfx_rect pill(struct gfx_rect r)
{
    if (vertical())
        return r;
    int32_t h = r.h - 6 < 40 ? r.h - 6 : 40;
    return gfx_rect_make(r.x, r.y + (r.h - h) / 2, r.w, h);
}

static int window_count(void)
{
    return stack_count;
}

bool desktop_clock_seconds(void)
{
    return settings_get_bool(desktop.settings, "clock", "show_seconds", false);
}

void desktop_clock_time(const struct date_time *dt, char *out, size_t size,
                        bool may_show_seconds)
{
    prefs_clock_text(out, size, dt->hour, dt->minute, dt->second,
                     settings_get_bool(desktop.settings, "clock", "format_24h", true),
                     may_show_seconds && desktop_clock_seconds());
}

static void clock_text(char *out, size_t size)
{
    static const char *const days[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char *const months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    int64_t seconds = 0;
    desktop_unix_time(&seconds);
    struct date_time dt;
    time_from_unix(seconds, &dt);
    char time[16];
    desktop_clock_time(&dt, time, sizeof time, true);
    if (settings_get_bool(desktop.settings, "clock", "show_date", true)) {
        /* in the person's date format, without the year (Settings > Region) */
        char date[48];
        system_date_text(date, sizeof date, desktop.choices.date_format, days[dt.weekday % 7],
                         dt.year, dt.month, dt.day, months[(dt.month + 11) % 12], false);
        snprintf(out, size, "%s   %s", date, time);
    } else {
        strlcpy(out, time, size);
    }
}

#define ICONS_SHOWN 4

/* --- the items (shell stage 2): where each sits, from [panel] in
 * desktop.conf (panel_items.h). The parts are the items, one to one. */
_Static_assert(PART_APPS == PANEL_ITEM_APPS + 1 && PART_DESKTOP == PANEL_ITEM_DESKTOP + 1 &&
               PART_TRANSFERS == PANEL_ITEM_TRANSFERS + 1 &&
               PART_LAST - PART_FIRST + 1 == PANEL_ITEM_COUNT, "a part per panel item");

static struct panel_items arrangement;
static bool arrangement_read;

static void read_once(void)
{
    if (!arrangement_read)
        panel_items_reread();
}

/* Take a new shape: redraw where the panel was and where it is, and
 * give the windows the new work area. */
static void shape_take(const struct panel_shape *next, bool settled)
{
    if (memcmp(next, &shape, sizeof shape) == 0)
        return;
    damage(full_rect());
    shape = *next;
    if (!shape.autohide) {
        revealed = false;
        hide_at = 0;
    }
    drawn_out = panel_out();
    damage(full_rect());
    if (settled)
        layout_work_changed();
}

/* Read [panel] again (at start, and when the settings change): the
 * items' places and the panel's shape. */
void panel_items_reread(void)
{
    const char *keys[PANEL_ZONES] = { "start", "centre", "end" };
    const char *v[PANEL_ZONES + 1];
    for (int z = 0; z < PANEL_ZONES; z++)
        v[z] = settings_get_string(desktop.settings, "panel", keys[z], NULL);
    v[PANEL_ZONES] = settings_get_string(desktop.settings, "panel", "hidden", "");
    struct panel_items next;
    panel_items_read(&next, v[0], v[1], v[2], v[PANEL_ZONES]);
    bool first = !arrangement_read;
    arrangement_read = true;            /* (before the shape: it asks) */
    if (first || memcmp(&next, &arrangement, sizeof next) != 0) {
        arrangement = next;
        damage(panel_rect());
    }
    struct settings *st = desktop.settings;
    struct panel_shape sh;
    panel_shape_read(&sh, settings_get_string(st, "panel", "position", "top"),
                     settings_get_int(st, "panel", "height", PANEL_HEIGHT_DEFAULT),
                     settings_get_int(st, "panel", "width", PANEL_WIDTH_DEFAULT),
                     settings_get_bool(st, "panel", "locked", true),
                     settings_get_bool(st, "panel", "autohide", false),
                     settings_get_int(st, "panel", "gap", PANEL_GAP_DEFAULT));
    sh.kovalen_look = settings_get_bool(st, "panel", "kovalen_look", false);
    if (drag_size == 0)                 /* (not under the person's drag) */
        shape_take(&sh, !first);
}

void panel_items_use(const struct panel_items *p)
{
    read_once();
    arrangement = *p;
    damage(panel_rect());
}

void panel_shape_use(const struct panel_shape *s)
{
    read_once();
    shape_take(s, true);
}

const struct panel_items *panel_arrangement(void)
{
    read_once();
    return &arrangement;
}

static int32_t windows_width(void)
{
    int n = window_count();
    if (n == 0)
        return gfx_text_width(desktop.font, "No open apps") + 8 + 8 + 20;
    int icons = n < ICONS_SHOWN ? n : ICONS_SHOWN;
    char count[8];
    snprintf(count, sizeof count, "%d", n);
    return 16 + (icons - 1) * 12 + 7 + gfx_text_width(desktop.font_bold, count) + 8 + 8 + 20;
}

/* The keyboard layout in use ("us", "de"...), as the input hub says. */
static const char *layout_code(void)
{
    static char code[INPUT_LAYOUT_NAME_MAX];
    struct input_state st;
    if (input_state(&st) == 0) {
        st.layout[INPUT_LAYOUT_NAME_MAX - 1] = '\0';
        strlcpy(code, st.layout, sizeof code);
    }
    if (code[0] == '\0')
        strlcpy(code, "us", sizeof code);
    return code;
}

/* A part's width now: 0 when hidden, or when there is nothing to show
 * (no battery, no sound card, no network adapter). */
static int32_t part_width(enum part p)
{
    if (!panel_items_shown(panel_arrangement(), (int)p - 1))
        return 0;
    /* Kovalen Look (the owner, 23 December 2026): the middle of the panel
     * is all the app's menus' - what stands in the centre zone (the
     * clock, by default) steps aside while an app is in the look; an app
     * with no menu bar leaves it there (nothing to make room for) */
    if (klook_window() != NULL && klook_window()->menubar.count > 0) {
        enum panel_zone z;
        int at;
        panel_items_where(panel_arrangement(), (int)p - 1, &z, &at);
        if (z == PANEL_CENTRE)
            return 0;
    }
    switch (p) {
    case PART_APPS: {
        /* Kovalen Look: the app's name, while it is in the look */
        const char *name = klook_app_name();
        if (name == NULL)
            return gfx_text_width(desktop.font_bold, "Applications") + 22;
        int32_t w = gfx_text_width(desktop.font_bold, name);
        return (w < 200 ? w : 200) + 22;
    }
    case PART_WINDOWS:  return windows_width();
    case PART_CLOCK: {
        char text[48];
        clock_text(text, sizeof text);
        return gfx_text_width(desktop.font_bold, text) + 24;
    }
    case PART_TRAY:     return 26;
    case PART_KEYBOARD: return gfx_text_width(desktop.font_small, layout_code()) + 12 + 18;
    case PART_POWER:    return GLYPH_W;
    case PART_BATTERY:  return battery_icon_shown() ? BATTERY_W : 0;
    case PART_NETWORK:  return net_icon_shown() ? GLYPH_W : 0;
    case PART_VOLUME:   return volume_icon_shown() ? GLYPH_W : 0;
    case PART_BELL:     return GLYPH_W;
    case PART_DESKTOP:  return DESKTOP_W;
    /* TR3: only while copies, moves or deletes are active (so a panel
     * with none looks as before) */
    case PART_TRANSFERS: return transfers_active() > 0 ? GLYPH_W : 0;
    default:            return 0;
    }
}

/* A part's length down a narrow side panel (icons only): 0 when it
 * isn't shown, as part_width. */
static int32_t clock_column_height(void);

static int32_t part_height(enum part p)
{
    if (part_width(p) == 0)
        return 0;
    switch (p) {
    case PART_APPS:    return 40;
    case PART_WINDOWS: {
        int n = window_count();
        int icons = n < ICONS_SHOWN ? n : ICONS_SHOWN;
        return n == 0 ? 36 : 8 + 16 + (icons - 1) * 10 + 4 + 14 + 6;
    }
    case PART_CLOCK:   return clock_column_height();
    case PART_TRAY:
    case PART_KEYBOARD: return 26;
    case PART_DESKTOP: return DESKTOP_W;
    default:           return GLYPH_W;
    }
}

/* Its length along the panel: across along the top or bottom, down at a
 * side (a wide side panel gives each part a row). */
static int32_t part_length(enum part p)
{
    if (!vertical())
        return part_width(p);
    if (wide())
        return part_width(p) == 0 ? 0 : p == PART_DESKTOP ? DESKTOP_W : 32;
    return part_height(p);
}

/* The part's rectangle at `pos` along the panel, `len` long. */
static struct gfx_rect part_at_pos(int32_t pos, int32_t len)
{
    struct gfx_rect bar = full_rect();
    if (vertical())
        return gfx_rect_make(bar.x + 4, pos, bar.w - 8, len);
    return gfx_rect_make(pos, bar.y, len, bar.h);
}

/* Every part's place, from the arrangement, along the panel (left to
 * right, or down a side panel):
 *   start   from the start (4 px in), 4 px apart;
 *   end     from the far end inwards, 2 px apart - 4 px from the end
 *           and next to the show-desktop strip, which sits flush
 *           against it;
 *   centre  centred, 4 px apart, pushed aside rather than over the
 *           start or the end.
 * A part not shown gets an empty rectangle where it would be (a drop-
 * down opened from it, by a key or the scene, still opens there). Cheap
 * (a dozen lengths), so it is worked out when asked rather than kept and
 * gone stale. */
static void layout(struct gfx_rect rects[PART_LAST + 1])
{
    const struct panel_items *a = panel_arrangement();
    int32_t length = vertical() ? desktop.height : desktop.width;
    for (int p = 0; p <= PART_LAST; p++)
        rects[p] = gfx_rect_make(0, 0, 0, 0);
    int32_t pos = 4;
    for (int i = 0; i < a->count[PANEL_START]; i++) {
        enum part p = (enum part)(a->order[PANEL_START][i] + 1);
        int32_t len = part_length(p);
        rects[p] = part_at_pos(pos, len);
        if (len > 0)
            pos += len + 4;
    }
    int32_t start_end = pos;
    int32_t end = length;
    enum part after = PART_NOTHING;     /* the part further along, placed last */
    for (int i = a->count[PANEL_END] - 1; i >= 0; i--) {
        enum part p = (enum part)(a->order[PANEL_END][i] + 1);
        int32_t len = part_length(p);
        if (len == 0) {
            rects[p] = part_at_pos(end, 0);
            continue;
        }
        int32_t gap = after == PART_NOTHING ? (p == PART_DESKTOP ? 0 : 4)
                      : (p == PART_DESKTOP || after == PART_DESKTOP) ? 4 : 2;
        end -= gap + len;
        rects[p] = part_at_pos(end, len);
        after = p;
    }
    int32_t total = 0, shown = 0;
    for (int i = 0; i < a->count[PANEL_CENTRE]; i++) {
        int32_t len = part_length((enum part)(a->order[PANEL_CENTRE][i] + 1));
        if (len > 0) {
            total += (shown > 0 ? 4 : 0) + len;
            shown++;
        }
    }
    pos = (length - total) / 2;
    if (pos + total > end - 4)
        pos = end - 4 - total;
    if (pos < start_end)
        pos = start_end;
    for (int i = 0; i < a->count[PANEL_CENTRE]; i++) {
        enum part p = (enum part)(a->order[PANEL_CENTRE][i] + 1);
        int32_t len = part_length(p);
        rects[p] = part_at_pos(pos, len);
        if (len > 0)
            pos += len + 4;
    }
}

void panel_look_spans(struct gfx_rect *bar, int32_t *from, int32_t *to, int32_t *end)
{
    const struct panel_items *a = panel_arrangement();
    struct gfx_rect rects[PART_LAST + 1];
    layout(rects);
    *bar = full_rect();
    *from = 4;
    *end = desktop.width;
    for (int i = 0; i < a->count[PANEL_START]; i++) {
        struct gfx_rect r = rects[a->order[PANEL_START][i] + 1];
        if (!gfx_rect_empty(r) && r.x + r.w + 4 > *from)
            *from = r.x + r.w + 4;
    }
    for (int i = 0; i < a->count[PANEL_END]; i++) {
        struct gfx_rect r = rects[a->order[PANEL_END][i] + 1];
        if (!gfx_rect_empty(r) && r.x < *end)
            *end = r.x;
    }
    *to = *end;
    for (int i = 0; i < a->count[PANEL_CENTRE]; i++) {
        struct gfx_rect r = rects[a->order[PANEL_CENTRE][i] + 1];
        if (!gfx_rect_empty(r) && r.x < *to)
            *to = r.x;
    }
}

static struct gfx_rect part_rect(enum part p)
{
    struct gfx_rect rects[PART_LAST + 1];
    if (p < PART_FIRST || p > PART_LAST)
        return gfx_rect_make(0, 0, 0, 0);
    layout(rects);
    return rects[p];
}

static struct gfx_rect apps_rect(void)      { return part_rect(PART_APPS); }
static struct gfx_rect windows_rect(void)   { return part_rect(PART_WINDOWS); }
static struct gfx_rect bell_rect(void)      { return part_rect(PART_BELL); }
static struct gfx_rect volume_rect(void)    { return part_rect(PART_VOLUME); }
static struct gfx_rect network_rect(void)   { return part_rect(PART_NETWORK); }
static struct gfx_rect battery_rect(void)   { return part_rect(PART_BATTERY); }
static struct gfx_rect power_rect(void)     { return part_rect(PART_POWER); }
static struct gfx_rect keyboard_rect(void)  { return part_rect(PART_KEYBOARD); }
static struct gfx_rect tray_rect(void)      { return part_rect(PART_TRAY); }
static struct gfx_rect desktop_strip_rect(void) { return part_rect(PART_DESKTOP); }

struct gfx_rect panel_item_rect(int item)
{
    return part_rect((enum part)(item + 1));
}

struct gfx_rect panel_clock_rect(void)
{
    return part_rect(PART_CLOCK);
}

/* Where a drop-down `w` wide opens under a part: aligned with its left
 * edge in the start zone, its right edge in the end zone, centred in the
 * centre - and kept on the screen. A hidden part: the zone's edge. */
int32_t panel_anchor_x(int item, int32_t w)
{
    enum panel_zone z;
    int at;
    panel_items_where(panel_arrangement(), item, &z, &at);
    struct gfx_rect r = part_rect((enum part)(item + 1));
    int32_t x;
    if (z == PANEL_END)
        x = gfx_rect_empty(r) ? desktop.width - 4 - w : r.x + r.w - w;
    else if (z == PANEL_CENTRE)
        x = gfx_rect_empty(r) ? (desktop.width - w) / 2 : r.x + r.w / 2 - w / 2;
    else
        x = gfx_rect_empty(r) ? 4 : r.x;
    if (x + w > desktop.width - 4)
        x = desktop.width - 4 - w;
    if (x < 4)
        x = 4;
    return x;
}

static enum part part_at(int32_t x, int32_t y)
{
    if (!panel_out())
        return PART_NOTHING;
    for (enum part p = PART_FIRST; p <= PART_LAST; p++)
        if (gfx_rect_contains(part_rect(p), x, y))
            return p;
    return PART_NOTHING;
}

/* The pop-up each part opens. */
static enum popup_kind part_popup(enum part p)
{
    switch (p) {
    case PART_APPS:    return POPUP_LAUNCHER;
    case PART_WINDOWS: return POPUP_WINDOWLIST;
    case PART_CLOCK:   return POPUP_CALENDAR;
    case PART_POWER:   return POPUP_QUICK;
    case PART_BATTERY: return POPUP_BATTERY;
    case PART_BELL:    return POPUP_NOTIFY;
    case PART_NETWORK: return POPUP_NETWORK;
    case PART_VOLUME:  return POPUP_VOLUME;
    case PART_TRAY:    return POPUP_TRAY;
    default:           return POPUP_NONE;
    }
}

static bool part_open(enum part p)
{
    return part_popup(p) != POPUP_NONE && popup.kind == part_popup(p);
}

/* ------------------------------------------------------------ drawing -- */

/* A small icon (16 or more) scaled to `size`, faded by `opacity`. */
static void draw_icon(struct gfx_surface *s, const struct app_icon *icon, int32_t x, int32_t y,
                      int32_t size, uint32_t opacity)
{
    const struct gfx_surface *src = size <= 16 ? &icon->small : size <= 32 ? &icon->medium
                                                                           : &icon->large;
    if (src->width == size && src->height == size) {
        gfx_blend(s, x, y, src, gfx_surface_rect(src), opacity);
        return;
    }
    if (opacity < 255) {
        /* Scaling can't fade: use the nearest size that needs no scaling. */
        src = size < 32 ? &icon->small : &icon->medium;
        gfx_blend(s, x + (size - src->width) / 2, y + (size - src->height) / 2, src,
                  gfx_surface_rect(src), opacity);
        return;
    }
    gfx_blit_scaled(s, gfx_rect_make(x, y, size, size), src, gfx_surface_rect(src),
                    GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
}

/* Transfers (TR3): two arrows, one each way - kui's KUI_MARK_TRANSFERS,
 * the one drawing of it (K932: the copy box's Transfers button shows the
 * same mark); the badge in the corner is how many jobs are active (9+
 * shows 9), amber while one waits for the person, the accent otherwise. */
static void draw_transfers_glyph(struct gfx_surface *s, struct gfx_rect r, uint32_t color)
{
    kui_mark_draw(s, r, KUI_MARK_TRANSFERS, color, 100);
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    uint32_t n = transfers_active();
    if (n == 0)
        return;
    uint32_t badge = transfers_waiting() ? gfx_rgb(0xF0, 0xB4, 0x3C) : FLAT_ACCENT;
    float bx = cx + 7.0f, by = cy - 7.0f;
    gfx_fill_circle(s, bx, by, 5.5f, badge);
    char digit[2] = { (char)('0' + (n > 9 ? 9 : n)), '\0' };
    struct gfx_rect at = gfx_rect_make((int32_t)(bx - 5.5f), (int32_t)(by - 6.5f), 11, 12);
    gfx_draw_text_in(s, desktop.font_small, at, digit, GFX_ALIGN_CENTER, gfx_rgb(0x10, 0x10, 0x10));
}

/* The power symbol (look/glyphs.c: shared with the login screen). */
void draw_power_glyph(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    glyph_power(s, cx, cy, 1.0f, color);
}

static void draw_part_background(struct gfx_surface *s, enum part p)
{
    if (gfx_rect_empty(part_rect(p)))
        return;                         /* hidden, or nothing to show */
    if (p == PART_DESKTOP) {
        /* Windows 7's corner: set off by a line, lit under the pointer. */
        struct gfx_rect r = desktop_strip_rect();
        if (vertical())
            r = gfx_rect_make(full_rect().x, r.y, full_rect().w, r.h);  /* edge to edge */
        if (hover == p)
            gfx_fill_rect(s, r, shell_state_face(shell_state_of(true, pressed == p),
                                                 pressed == p ? 0x3A : 0x26));
        /* the groove's dark half; high contrast has only the solid line */
        uint32_t shade = look.high_contrast ? look.panel
                       : look.dark ? gfx_rgba(0, 0, 0, 0x60) : look.panel;
        if (vertical()) {
            gfx_draw_hline(s, r.x + 4, r.y, r.w - 8, shell_line(0x30));
            gfx_draw_hline(s, r.x + 4, r.y - 1, r.w - 8, shade);
        } else {
            gfx_draw_vline(s, r.x, r.y + 4, r.h - 8, shell_line(0x30));
            gfx_draw_vline(s, r.x - 1, r.y + 4, r.h - 8, shade);
        }
        return;
    }
    struct gfx_rect r = pill(part_rect(p));
    int32_t radius = r.h / 2 < PILL_RADIUS ? r.h / 2 : PILL_RADIUS;
    if (vertical())
        radius = 6;                     /* a rounded square, not a pill */
    if (p == PART_WINDOWS)
        gfx_fill_round_rect(s, r, radius, PILL_BACKGROUND);
    if (hover == p || part_open(p))
        draw_flat_hover(s, r, radius, pressed == p || part_open(p));
}

/* The open apps: their icons overlapping, how many, and a chevron. */
static void draw_windows_part(struct gfx_surface *s, struct gfx_rect wr)
{
    int32_t mid = wr.y + wr.h / 2;
    int n = window_count();
    int32_t x = wr.x + 10;
    if (n == 0) {
        int32_t tw = gfx_text_width(desktop.font, "No open apps");
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(x, wr.y, tw, wr.h), "No open apps",
                         GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        x += tw + 8;
    } else {
        struct window *list[MAX_WINDOWS];
        int count = winlist_by_age(list, MAX_WINDOWS);
        int icons = count < ICONS_SHOWN ? count : ICONS_SHOWN;
        /* The newest on top, at the right. */
        for (int i = 0; i < icons; i++) {
            struct window *w = list[count - icons + i];
            draw_icon(s, w->icon, x + i * 12, mid - 8, 16, w->minimized ? 0x99 : 255);
        }
        x += 16 + (icons - 1) * 12 + 7;
        char text[8];
        snprintf(text, sizeof text, "%d", n);
        int32_t tw = gfx_text_width(desktop.font_bold, text);
        gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(x, wr.y, tw, wr.h), text,
                         GFX_ALIGN_LEFT, FLAT_TEXT);
        x += tw + 8;
    }
    draw_chevron(s, (float)x + 4.0f, (float)mid + 0.5f, popup.kind == POPUP_WINDOWLIST,
                 FLAT_TEXT);
}

/* The same down a narrow side panel: the icons overlapping downwards,
 * then how many. */
static void draw_windows_column(struct gfx_surface *s, struct gfx_rect wr)
{
    int n = window_count();
    int32_t cx = wr.x + wr.w / 2;
    char text[8];
    snprintf(text, sizeof text, "%d", n);
    if (n == 0) {
        gfx_draw_text_in(s, desktop.font_bold, wr, text, GFX_ALIGN_CENTER, FLAT_TEXT_DIM);
        return;
    }
    struct window *list[MAX_WINDOWS];
    int count = winlist_by_age(list, MAX_WINDOWS);
    int icons = count < ICONS_SHOWN ? count : ICONS_SHOWN;
    int32_t y = wr.y + 8;
    for (int i = 0; i < icons; i++) {
        struct window *w = list[count - icons + i];
        draw_icon(s, w->icon, cx - 8, y + i * 10, 16, w->minimized ? 0x99 : 255);
    }
    y += 16 + (icons - 1) * 10 + 4;
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(wr.x, y, wr.w, 14), text,
                     GFX_ALIGN_CENTER, FLAT_TEXT);
}

/* "Applications" as an icon: nine dots, as app grids are drawn. */
static void draw_apps_glyph(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    for (int row = -1; row <= 1; row++)
        for (int col = -1; col <= 1; col++)
            gfx_fill_circle(s, cx + 5.0f * (float)col, cy + 5.0f * (float)row, 1.7f, color);
}

/* The clock down a narrow side panel, one short line under another so
 * the panel stays narrow (the owner, 23 December 2026): the time split
 * at its colons - "15", "··", "42" (the colon drawn on its side;
 * "··", "07" with seconds; "PM" after
 * on a 12-hour clock) - then, with the date on, the day, its number and
 * the month - "Wed", "23", "Dec". */
#define CLOCK_LINES     10
#define CLOCK_NUMBER_H  15      /* a line of the time                  */
#define CLOCK_COLON_H   9       /* a colon between them                */
#define CLOCK_DATE_H    13      /* a line of the date                  */
#define CLOCK_PAD       6       /* above and below, and between the two */

struct clock_line {
    char text[8];
    int32_t h;
    bool date;
};

static int clock_lines(struct clock_line out[CLOCK_LINES])
{
    int64_t seconds = 0;
    desktop_unix_time(&seconds);
    struct date_time dt;
    time_from_unix(seconds, &dt);
    char time[16];
    desktop_clock_time(&dt, time, sizeof time, true);
    int n = 0;
    const char *t = time;
    while (*t != '\0' && n < CLOCK_LINES - 3) {
        size_t len = 0;                 /* up to the next colon or space */
        while (t[len] != '\0' && t[len] != ':' && t[len] != ' ')
            len++;
        if (len > 0) {
            size_t keep = len < sizeof out[n].text - 1 ? len : sizeof out[n].text - 1;
            memcpy(out[n].text, t, keep);
            out[n].text[keep] = '\0';
            out[n].h = CLOCK_NUMBER_H;
            out[n++].date = false;
            t += len;
        }
        if (*t == ':' && n < CLOCK_LINES - 3) {
            strlcpy(out[n].text, ":", sizeof out[n].text);
            out[n].h = CLOCK_COLON_H;
            out[n++].date = false;
        }
        if (*t != '\0')
            t++;
    }
    if (settings_get_bool(desktop.settings, "clock", "show_date", true)) {
        static const char *const days[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        static const char *const months[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
        strlcpy(out[n].text, days[dt.weekday % 7], sizeof out[n].text);
        snprintf(out[n + 1].text, sizeof out[n + 1].text, "%d", dt.day % 100);
        strlcpy(out[n + 2].text, months[(dt.month + 11) % 12], sizeof out[n + 2].text);
        for (int i = n; i < n + 3; i++) {
            out[i].h = CLOCK_DATE_H;
            out[i].date = true;
        }
        n += 3;
    }
    return n;
}

static int32_t clock_column_height(void)
{
    struct clock_line lines[CLOCK_LINES];
    int n = clock_lines(lines);
    int32_t h = 2 * CLOCK_PAD;
    for (int i = 0; i < n; i++)
        h += lines[i].h + (i > 0 && lines[i].date && !lines[i - 1].date ? CLOCK_PAD : 0);
    return h;
}

static void draw_clock_column(struct gfx_surface *s, struct gfx_rect r)
{
    struct clock_line lines[CLOCK_LINES];
    int n = clock_lines(lines);
    int32_t y = r.y + CLOCK_PAD;
    for (int i = 0; i < n; i++) {
        if (i > 0 && lines[i].date && !lines[i - 1].date)
            y += CLOCK_PAD;
        if (strcmp(lines[i].text, ":") == 0) {
            /* The colon turned on its side, two dots across: an upright
             * one looks wrong between stacked numbers (the owner). */
            float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)y + (float)lines[i].h / 2.0f;
            gfx_fill_circle(s, cx - 3.0f, cy, 1.4f, FLAT_TEXT);
            gfx_fill_circle(s, cx + 3.0f, cy, 1.4f, FLAT_TEXT);
            y += lines[i].h;
            continue;
        }
        const struct gfx_font *f = lines[i].date ? desktop.font_small : desktop.font_bold;
        gfx_draw_text_in(s, f, gfx_rect_make(r.x, y, r.w, lines[i].h), lines[i].text,
                         GFX_ALIGN_CENTER, lines[i].date ? FLAT_TEXT_DIM : FLAT_TEXT);
        y += lines[i].h;
    }
}

void panel_draw(struct gfx_surface *s)
{
    struct gfx_rect bar = panel_rect();
    if (gfx_rect_empty(gfx_rect_intersect(bar, s->clip)))
        return;
    gfx_fill_rect(s, bar, PANEL_BACKGROUND);
    if (!panel_out())
        return;                         /* hidden: the sliver only */
    /* The faint line on the inner edge. */
    switch (shape.edge) {
    case PANEL_EDGE_BOTTOM: gfx_draw_hline(s, bar.x, bar.y, bar.w, PANEL_EDGE); break;
    case PANEL_EDGE_LEFT:   gfx_draw_vline(s, bar.x + bar.w - 1, bar.y, bar.h, PANEL_EDGE); break;
    case PANEL_EDGE_RIGHT:  gfx_draw_vline(s, bar.x, bar.y, bar.h, PANEL_EDGE); break;
    default:                gfx_draw_hline(s, bar.x, bar.y + bar.h - 1, bar.w, PANEL_EDGE); break;
    }

    for (enum part p = PART_FIRST; p <= PART_LAST; p++)
        draw_part_background(s, p);

    bool icons = vertical() && !wide();
    struct gfx_rect ar = apps_rect();
    if (!gfx_rect_empty(ar)) {
        if (icons)
            draw_apps_glyph(s, (float)ar.x + (float)ar.w / 2.0f, (float)ar.y + (float)ar.h / 2.0f,
                            FLAT_TEXT);
        else
            gfx_draw_text_in(s, desktop.font_bold, gfx_rect_inset(ar, 4),
                             klook_app_name() != NULL ? klook_app_name() : "Applications",
                             GFX_ALIGN_CENTER, FLAT_TEXT);
    }
    struct gfx_rect wr = windows_rect();
    if (!gfx_rect_empty(wr)) {
        if (icons)
            draw_windows_column(s, wr);
        else
            draw_windows_part(s, wr);
    }
    struct gfx_rect cr = panel_clock_rect();
    if (!gfx_rect_empty(cr)) {
        if (icons) {
            draw_clock_column(s, cr);
        } else {
            char clock[48];
            clock_text(clock, sizeof clock);
            gfx_draw_text_in(s, desktop.font_bold, cr, clock, GFX_ALIGN_CENTER, FLAT_TEXT);
        }
    }

    /* The small parts: the tray's chevron, the layout in a little
     * outlined box, power, network, sound, the bell - each centred in
     * its place. */
#define CX(r) ((float)(r).x + (float)(r).w / 2.0f)
#define CY(r) ((float)(r).y + (float)(r).h / 2.0f)
    struct gfx_rect tr = tray_rect();
    if (!gfx_rect_empty(tr)) {
        draw_chevron(s, CX(tr), CY(tr) + 0.5f, popup.kind == POPUP_TRAY, FLAT_TEXT);
        if (tray_count() > 0)
            gfx_fill_circle(s, CX(tr), CY(tr) + 7.5f, 1.5f, FLAT_TEXT);
    }
    struct gfx_rect vr = volume_rect();     /* (empty when not shown) */
    if (!gfx_rect_empty(vr))
        draw_speaker(s, CX(vr) + 1.0f, CY(vr), FLAT_TEXT);
    struct gfx_rect nr = network_rect();
    if (!gfx_rect_empty(nr))
        draw_net_glyph(s, CX(nr), CY(nr), FLAT_TEXT);
    struct gfx_rect br = battery_rect();
    if (!gfx_rect_empty(br))
        draw_battery_glyph(s, CX(br), CY(br), FLAT_TEXT);
    struct gfx_rect bl = bell_rect();
    if (!gfx_rect_empty(bl)) {
        draw_bell(s, CX(bl), CY(bl), FLAT_TEXT);
        if (notify_unseen() > 0)
            gfx_fill_circle(s, CX(bl) + 5.5f, CY(bl) - 5.5f, 2.8f, gfx_rgb(0xFF, 0x5A, 0x4A));
    }
    struct gfx_rect xr = part_rect(PART_TRANSFERS);
    if (!gfx_rect_empty(xr))
        draw_transfers_glyph(s, xr, FLAT_TEXT);
    struct gfx_rect kr = keyboard_rect();
    if (!gfx_rect_empty(kr)) {
        int32_t bw = gfx_text_width(desktop.font_small, layout_code()) + 12;
        struct gfx_rect box = gfx_rect_make(kr.x + (kr.w - bw) / 2, kr.y + kr.h / 2 - 8, bw, 16);
        gfx_draw_round_rect(s, box, 4, 1, shell_tint(0xB0));
        gfx_draw_text_in(s, desktop.font_small, box, layout_code(), GFX_ALIGN_CENTER,
                         FLAT_TEXT);
    }
    struct gfx_rect pr = power_rect();
    if (!gfx_rect_empty(pr))
        draw_power_glyph(s, CX(pr), CY(pr) + 1.0f, FLAT_TEXT);
#undef CX
#undef CY
    klook_draw(s);                       /* Kovalen Look: an app's menu bar */
}

/* Settings, at one of its pages. */
static void open_settings(const char *page)
{
    char command[64];
    snprintf(command, sizeof command, "settings %s", page);
    if (program_launch(command) < 0)
        message_box("Settings", "Settings couldn't be started.", "info");
}

/* ------------------------------------------------- the open-apps list -- */

struct wl_entry {
    struct window  *window;             /* a window, or NULL: a pinned app */
    int             app;                /* the pinned app                  */
    struct gfx_rect rect;               /* on the screen                   */
};

static struct {
    struct wl_entry entries[WL_MAX];
    int             count;
    int             windows;            /* entries[0..windows) are windows */
    bool            icons_only;
    int             hover, selected;    /* entry, or -1                    */
    bool            hover_close;        /* on the hovered row's X          */
    int             hover_mode;         /* 0 none, 1 titles, 2 icons       */
    int32_t         pinned_y;           /* the "Pinned" heading, or 0      */
} wl;

static void wl_read_mode(void)
{
    const char *mode = settings_get_string(desktop.settings, "layout", "window_list", "titles");
    wl.icons_only = strcmp(mode, "icons") == 0;
}

static struct gfx_rect wl_mode_button(int which)       /* 1 titles, 2 icons */
{
    struct gfx_rect p = popup.rect;
    return gfx_rect_make(p.x + p.w - 10 - (3 - which) * 30, p.y + 9, 26, 22);
}

static struct gfx_rect wl_close_rect(const struct wl_entry *e)
{
    return gfx_rect_make(e->rect.x + e->rect.w - 32, e->rect.y + (e->rect.h - 24) / 2, 24, 24);
}

/* Lay the entries out under a pop-up whose top left is (x, y); returns
 * the height. */
static int32_t wl_layout(int32_t x, int32_t y)
{
    int32_t at = y + WL_HEADER;
    int32_t inner = WL_W - 2 * WL_PAD;
    int per_row = inner / WL_CELL_W;
    int32_t lead = x + WL_PAD + (inner - per_row * WL_CELL_W) / 2;
    if (wl.windows == 0)
        at += WL_ROW;                   /* "No open apps" */
    for (int i = 0; i < wl.windows; i++) {
        if (wl.icons_only)
            wl.entries[i].rect = gfx_rect_make(lead + (i % per_row) * WL_CELL_W,
                                               at + (i / per_row) * WL_CELL_H, WL_CELL_W,
                                               WL_CELL_H);
        else
            wl.entries[i].rect = gfx_rect_make(x + WL_PAD, at + i * WL_ROW, inner, WL_ROW);
    }
    if (wl.windows > 0)
        at += wl.icons_only ? ((wl.windows + per_row - 1) / per_row) * WL_CELL_H
                            : wl.windows * WL_ROW;
    wl.pinned_y = 0;
    int pinned = wl.count - wl.windows;
    if (pinned > 0) {
        at += 4;
        wl.pinned_y = at;
        at += WL_SECTION;
        for (int k = 0; k < pinned; k++) {
            struct wl_entry *e = &wl.entries[wl.windows + k];
            if (wl.icons_only)
                e->rect = gfx_rect_make(lead + (k % per_row) * WL_CELL_W,
                                        at + (k / per_row) * WL_CELL_H, WL_CELL_W, WL_CELL_H);
            else
                e->rect = gfx_rect_make(x + WL_PAD, at + k * WL_PINNED_ROW, inner,
                                        WL_PINNED_ROW);
        }
        at += wl.icons_only ? ((pinned + per_row - 1) / per_row) * WL_CELL_H
                            : pinned * WL_PINNED_ROW;
    }
    return at + WL_PAD - y;
}

/* Collect the entries (windows, then pinned apps not running) and size
 * the pop-up to them. */
static struct gfx_rect wl_build(void)
{
    /* The window list's own order (winlist.c): what WM_LIST_WINDOWS
     * gives other programs, so a dock or task manager agrees with us. */
    struct window *list[MAX_WINDOWS];
    int n = winlist_by_age(list, MAX_WINDOWS);
    wl.count = 0;
    for (int i = 0; i < n; i++)
        wl.entries[wl.count++] = (struct wl_entry){ list[i], list[i]->app, { 0, 0, 0, 0 } };
    wl.windows = wl.count;
    for (int a = 0; a < app_count && wl.count < WL_MAX; a++) {
        if (!app_pinned(a))
            continue;
        bool running = false;
        for (int i = 0; i < n; i++)
            running |= list[i]->app == a;
        if (!running)
            wl.entries[wl.count++] = (struct wl_entry){ NULL, a, { 0, 0, 0, 0 } };
    }
    /* Too many for the screen: drop pinned apps, then windows. */
    struct gfx_rect anchor = windows_rect();
    int32_t h = wl_layout(0, 0);
    while (h > panel_flyout_room() && wl.count > 0) {
        wl.count--;
        if (wl.windows > wl.count)
            wl.windows = wl.count;
        h = wl_layout(0, 0);
    }
    struct gfx_rect r = panel_flyout(anchor, anchor.x, WL_W, h);
    wl_layout(r.x, r.y);                /* the rows where it really is */
    if (wl.hover >= wl.count)
        wl.hover = -1;
    if (wl.selected >= wl.count)
        wl.selected = wl.count - 1;
    return r;
}

static const char *wl_subtitle(const struct window *w)
{
    if (w->app >= 0)
        return apps[w->app].name;
    return w->client == NULL ? "Kovalen" : "Program";
}

static void wl_draw(struct gfx_surface *s)
{
    struct gfx_rect p = popup.rect;
    draw_popup_shadow(s, p, 10);
    draw_flyout(s, p, 10);

    /* The header: the title and the two looks. */
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(p.x + 14, p.y + 9, 140, 22), "Open apps",
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    for (int m = 1; m <= 2; m++) {
        struct gfx_rect b = wl_mode_button(m);
        bool current = (m == 2) == wl.icons_only;
        /* high contrast: the mode that is on has a white edge, the one
         * under the pointer the hover face (both a face would be alike) */
        if (current && !look.high_contrast)
            gfx_fill_round_rect(s, b, 5, look.dark ? gfx_rgba(0, 0, 0, 0x50) : shell_tint(0x14));
        if (wl.hover_mode == m)
            draw_flat_hover(s, b, 5, false);
        if (current && look.high_contrast)
            gfx_draw_round_rect(s, b, 5, 2, look.text);
        uint32_t c = current ? FLAT_TEXT : FLAT_TEXT_DIM;
        int32_t cx = b.x + b.w / 2, cy = b.y + b.h / 2;
        if (m == 1) {
            /* Icons and titles: a square and a line, twice. */
            for (int r = 0; r < 2; r++) {
                gfx_fill_rect(s, gfx_rect_make(cx - 7, cy - 5 + r * 6, 4, 4), c);
                gfx_fill_rect(s, gfx_rect_make(cx - 1, cy - 4 + r * 6, 8, 2), c);
            }
        } else {
            /* Icons only: four squares. */
            for (int r = 0; r < 2; r++)
                for (int k = 0; k < 2; k++)
                    gfx_fill_rect(s, gfx_rect_make(cx - 5 + k * 6, cy - 5 + r * 6, 4, 4), c);
        }
    }
    gfx_draw_hline(s, p.x + 10, p.y + WL_HEADER - 2, p.w - 20, look.separator);

    if (wl.windows == 0)
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(p.x, p.y + WL_HEADER, p.w, WL_ROW),
                         "No open apps", GFX_ALIGN_CENTER, FLAT_TEXT_DIM);
    if (wl.pinned_y != 0)
        gfx_draw_text_in(s, desktop.font_small,
                         gfx_rect_make(p.x + 14, wl.pinned_y, p.w - 28, WL_SECTION), "PINNED",
                         GFX_ALIGN_LEFT, FLAT_TEXT_DIM);

    struct window *active = window_active();
    for (int i = 0; i < wl.count; i++) {
        struct wl_entry *e = &wl.entries[i];
        struct gfx_rect r = e->rect;
        struct window *w = e->window;
        bool is_active = w != NULL && w == active && !w->minimized;
        if (i == wl.hover || i == wl.selected)
            draw_flat_hover(s, gfx_rect_make(r.x, r.y + 1, r.w, r.h - 2), 6, false);
        const struct app_icon *icon = w != NULL ? w->icon : icon_get(apps[e->app].icon);
        uint32_t opacity = w != NULL && w->minimized ? 0x99 : 255;
        if (wl.icons_only) {
            if (is_active)
                gfx_fill_round_rect(s, gfx_rect_make(r.x + r.w / 2 - 9, r.y + r.h - 5, 18, 3), 1,
                                    FLAT_ACCENT);
            draw_icon(s, icon, r.x + (r.w - 32) / 2, r.y + (r.h - 32) / 2 - 1, 32, opacity);
            continue;
        }
        if (is_active)
            gfx_fill_round_rect(s, gfx_rect_make(r.x + 2, r.y + (r.h - 18) / 2, 3, 18), 1,
                                FLAT_ACCENT);
        int32_t size = w != NULL ? 24 : 20;
        draw_icon(s, icon, r.x + 14, r.y + (r.h - size) / 2, size, opacity);
        int32_t tx = r.x + 48;
        int32_t room = r.w - 48 - (i == wl.hover && w != NULL ? 40 : 10);
        if (w == NULL) {
            gfx_draw_text_in(s, desktop.font, gfx_rect_make(tx, r.y, room, r.h),
                             apps[e->app].name, GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
            continue;
        }
        gfx_draw_text_in(s, is_active ? desktop.font_bold : desktop.font,
                         gfx_rect_make(tx, r.y + 5, room, 18), w->title, GFX_ALIGN_LEFT,
                         FLAT_TEXT);
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(tx, r.y + 23, room, 15),
                         wl_subtitle(w), GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        if (i == wl.hover) {
            struct gfx_rect x = wl_close_rect(e);
            if (wl.hover_close)
                gfx_fill_round_rect(s, x, 5, gfx_rgba(0xC4, 0x2B, 0x1C, 0xE0));
            float cx = (float)x.x + 12.0f, cy = (float)x.y + 12.0f;
            gfx_draw_line_smooth(s, cx - 4.0f, cy - 4.0f, cx + 4.0f, cy + 4.0f, 1.5f, FLAT_TEXT);
            gfx_draw_line_smooth(s, cx - 4.0f, cy + 4.0f, cx + 4.0f, cy - 4.0f, 1.5f, FLAT_TEXT);
        }
    }
}

static int wl_entry_at(int32_t x, int32_t y)
{
    for (int i = 0; i < wl.count; i++)
        if (gfx_rect_contains(wl.entries[i].rect, x, y))
            return i;
    return -1;
}

/* Switch to the window - or minimize it, if it is the one in front. Or
 * start the pinned app. */
static void wl_open(int i)
{
    if (i < 0 || i >= wl.count)
        return;
    struct wl_entry e = wl.entries[i];
    popup_close();
    if (e.window == NULL) {
        app_launch(e.app, NULL);
    } else if (e.window == window_active() && !e.window->minimized) {
        window_minimize(e.window);
    } else {
        window_activate(e.window);
    }
}

static void wl_close_window(int i)
{
    if (i >= 0 && i < wl.windows)
        window_ask_close(wl.entries[i].window);
}

enum { WLM_SWITCH, WLM_MINIMIZE, WLM_NEW, WLM_PIN, WLM_SEPARATOR, WLM_CLOSE, WLM_COUNT };

static void window_menu_chosen(int index, void *context)
{
    struct window *w = window_find((uint32_t)(uintptr_t)context);
    if (w == NULL)
        return;
    switch (index) {
    case WLM_SWITCH:   window_activate(w); break;
    case WLM_MINIMIZE: window_minimize(w); break;
    case WLM_NEW:      app_launch(w->app, NULL); break;
    case WLM_PIN:      app_set_pinned(w->app, !app_pinned(w->app)); break;
    case WLM_CLOSE:    window_ask_close(w); break;
    default:          break;
    }
}

enum { PM_OPEN, PM_UNPIN, PM_COUNT };

static void pinned_menu_chosen(int index, void *context)
{
    int app = (int)(uintptr_t)context;
    if (index == PM_OPEN)
        app_launch(app, NULL);
    else if (index == PM_UNPIN)
        app_set_pinned(app, false);
}

static void wl_menu(int i, int32_t x, int32_t y)
{
    if (i < 0 || i >= wl.count)
        return;
    struct window *w = wl.entries[i].window;
    if (w == NULL) {
        /* A pinned app that isn't running: open it, or unpin it. */
        const struct menu_item items[PM_COUNT] = {
            [PM_OPEN]  = { .label = "Open", .disabled = false, .bold = true },
            [PM_UNPIN] = { .label = "Unpin from the panel", .disabled = false, .bold = false },
        };
        menu_open(x, y, false, items, PM_COUNT, pinned_menu_chosen,
                  (void *)(uintptr_t)wl.entries[i].app);
        return;
    }
    bool can_new = w->app >= 0 && apps[w->app].internal == NULL;
    const struct menu_item items[WLM_COUNT] = {
        [WLM_SWITCH]    = { .label = "Switch to", .disabled = false, .bold = true },
        [WLM_MINIMIZE]  = { .label = "Minimize", .disabled = w->minimized, .bold = false },
        [WLM_NEW]       = { .label = "New window", .disabled = !can_new, .bold = false },
        [WLM_PIN]       = { .label = app_pinned(w->app) ? "Unpin from the panel" : "Pin to the panel", .disabled = !app_pinnable(w->app), .bold = false },
        [WLM_SEPARATOR] = { .label = NULL, .disabled = false, .bold = false },
        [WLM_CLOSE]     = { .label = "Close", .disabled = false, .bold = false },
    };
    menu_open(x, y, false, items, WLM_COUNT, window_menu_chosen, (void *)(uintptr_t)w->id);
}

static void wl_save_mode(bool icons_only)
{
    if (icons_only == wl.icons_only)
        return;
    wl.icons_only = icons_only;
    if (desktop.settings != NULL) {
        settings_set_string(desktop.settings, "layout", "window_list",
                            icons_only ? "icons" : "titles");
        desk_save_soon();               /* saving.c: off the screen's path */
    }
    popup_resize(wl_build());
}

static bool wl_pointer(const struct input_event *e)
{
    int i = wl_entry_at(e->x, e->y);
    bool on_close = i >= 0 && i < wl.windows && !wl.icons_only &&
                    gfx_rect_contains(wl_close_rect(&wl.entries[i]), e->x, e->y);
    int mode = gfx_rect_contains(wl_mode_button(1), e->x, e->y)   ? 1
             : gfx_rect_contains(wl_mode_button(2), e->x, e->y) ? 2 : 0;
    if (i != wl.hover || on_close != wl.hover_close || mode != wl.hover_mode) {
        wl.hover = i;
        wl.hover_close = on_close;
        wl.hover_mode = mode;
        damage(popup.rect);
    }
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool middle_up = (e->changed & BUTTON_MIDDLE) && !(e->buttons & BUTTON_MIDDLE);
    bool right_up = (e->changed & BUTTON_RIGHT) && !(e->buttons & BUTTON_RIGHT);
    if (left_up && mode != 0)
        wl_save_mode(mode == 2);
    else if (left_up && on_close)
        wl_close_window(i);
    else if (left_up && i >= 0)
        wl_open(i);
    else if (middle_up && i >= 0)
        wl_close_window(i);
    else if (right_up && i >= 0)
        wl_menu(i, e->x, e->y);
    return true;
}

static bool wl_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    int per_row = wl.icons_only ? (WL_W - 2 * WL_PAD) / WL_CELL_W : 1;
    int s = wl.selected;
    switch (e->key) {
    case KEY_DOWN:  s = s < 0 ? 0 : s + per_row; break;
    case KEY_UP:    s = s < 0 ? wl.count - 1 : s - per_row; break;
    case KEY_RIGHT: if (wl.icons_only) s = s < 0 ? 0 : s + 1; break;
    case KEY_LEFT:  if (wl.icons_only) s = s < 0 ? 0 : s - 1; break;
    case KEY_HOME:  s = 0; break;
    case KEY_END:   s = wl.count - 1; break;
    case KEY_ENTER: case KEY_KP_ENTER: case KEY_SPACE:
        wl_open(wl.selected);
        return true;
    case KEY_DELETE:
        wl_close_window(wl.selected);
        return true;
    case KEY_ESCAPE:
        popup_close();
        return true;
    default:
        return true;
    }
    if (s < 0) s = 0;
    if (s >= wl.count) s = wl.count - 1;
    if (s != wl.selected) {
        wl.selected = s;
        damage(popup.rect);
    }
    return true;
}

static void wl_closed(void)
{
    wl.hover = wl.selected = -1;
    damage(panel_rect());
}

static void window_list_toggle(void)
{
    if (popup.kind == POPUP_WINDOWLIST) {
        popup_close();
        return;
    }
    wl_read_mode();
    wl.hover = -1;
    wl.hover_mode = 0;
    wl.selected = -1;
    struct popup p = {
        .kind = POPUP_WINDOWLIST,
        .rect = wl_build(),
        .draw = wl_draw,
        .pointer = wl_pointer,
        .key = wl_key,
        .closed = wl_closed,
    };
    popup_open(&p);
    /* The keyboard starts on the active window. */
    for (int i = 0; i < wl.windows; i++)
        if (wl.entries[i].window == window_active())
            wl.selected = i;
    damage(panel_rect());
}

void panel_settings_changed(void)
{
    panel_items_reread();               /* [panel]: the items' places */
    launcher_settings_changed();        /* [launcher], and the power item */
    if (popup.kind != POPUP_WINDOWLIST)
        return;
    bool was = wl.icons_only;
    wl_read_mode();
    if (was != wl.icons_only)
        popup_resize(wl_build());
}

/* ------------------------------------------------------------ pointer -- */

void panel_changed(void)
{
    if (popup.kind == POPUP_WINDOWLIST)
        popup_resize(wl_build());
    damage(panel_rect());
}

static void activate_part(enum part p)
{
    switch (p) {
    case PART_APPS:    main_menu_toggle(); break;
    case PART_WINDOWS: window_list_toggle(); break;
    case PART_CLOCK:   calendar_toggle(); break;
    case PART_KEYBOARD: open_settings("keyboard"); break;
    case PART_TRAY:    tray_toggle(tray_rect()); break;
    case PART_POWER:   quick_toggle(power_rect()); break;
    case PART_BATTERY: battery_flyout_toggle(battery_rect()); break;
    case PART_BELL:    notify_center_toggle(bell_rect()); break;
    case PART_NETWORK: net_flyout_toggle(network_rect()); break;
    case PART_VOLUME:  volume_flyout_toggle(volume_rect()); break;
    case PART_DESKTOP: windows_show_desktop(); break;
    case PART_TRANSFERS: transfers_open_window(); break;
    default:           break;
    }
    damage(panel_rect());
}

/* The panel's parts by their stable names (the shell scene, and the
 * item list of the panel's settings to come): "apps", "windows",
 * "clock", "keyboard", "tray", "power", "battery", "bell", "network",
 * "volume", "desktop", "transfers". False for an unknown name. */
bool panel_open_part(const char *name)
{
    int item = panel_item_find(name, strlen(name));
    if (item < 0)
        return false;
    activate_part((enum part)(item + 1));
    return true;
}

/* --- resizing (unlocked): drag the inner edge, PANEL_HEIGHT_MIN or
 * PANEL_WIDTH_MIN up to PANEL_SIZE_MAX px; saved when let go. */

/* (x, y) is on the inner edge an unlocked panel is resized by. */
static bool on_grip(int32_t x, int32_t y)
{
    if (shape.locked || !panel_out() || desktop.layout != LAYOUT_PANTHEON)
        return false;
    struct gfx_rect r = full_rect(), g;
    switch (shape.edge) {
    case PANEL_EDGE_BOTTOM: g = gfx_rect_make(r.x, r.y, r.w, GRIP); break;
    case PANEL_EDGE_LEFT:   g = gfx_rect_make(r.x + r.w - GRIP, r.y, GRIP, r.h); break;
    case PANEL_EDGE_RIGHT:  g = gfx_rect_make(r.x, r.y, GRIP, r.h); break;
    default:                g = gfx_rect_make(r.x, r.y + r.h - GRIP, r.w, GRIP); break;
    }
    return gfx_rect_contains(g, x, y);
}

bool panel_resizing(void)
{
    return drag_size > 0;
}

enum wm_cursor panel_cursor(int32_t x, int32_t y)
{
    if (!panel_resizing() && !on_grip(x, y))
        return WM_CURSOR_ARROW;
    return vertical() ? WM_CURSOR_RESIZE_LR : WM_CURSOR_RESIZE_UD;
}

/* The pointer while the edge is held (main.c hands it every event). */
void panel_resize_pointer(const struct input_event *e)
{
    int64_t size;
    switch (shape.edge) {
    case PANEL_EDGE_BOTTOM: size = desktop.height - e->y; break;
    case PANEL_EDGE_LEFT:   size = (int64_t)e->x + 1; break;
    case PANEL_EDGE_RIGHT:  size = desktop.width - e->x; break;
    default:                size = (int64_t)e->y + 1; break;
    }
    int32_t next = panel_size_clamp(shape.edge, size);
    if (next != drag_size) {
        struct gfx_rect before = full_rect();
        drag_size = next;
        damage(gfx_rect_union(before, full_rect()));
    }
    if (e->buttons & BUTTON_LEFT)
        return;
    /* Let go: keep it. The work area follows now, not at every step. */
    struct panel_shape next_shape = shape;
    if (vertical())
        next_shape.width = drag_size;
    else
        next_shape.height = drag_size;
    if (desktop.settings != NULL) {
        settings_set_int(desktop.settings, "panel", vertical() ? "width" : "height", drag_size);
        if (settings_save(desktop.settings) < 0)
            message_box("Panel", "The panel's new size couldn't be saved.", "error");
    }
    drag_size = 0;
    shape_take(&next_shape, true);
}

bool panel_pointer(const struct input_event *e)
{
    bool inside = gfx_rect_contains(panel_rect(), e->x, e->y);
    enum part p = inside ? part_at(e->x, e->y) : PART_NOTHING;
    /* Kovalen Look: dragging the app's name down takes the window off
     * the top, as its title bar would */
    struct window *lw = klook_window();
    if (lw != NULL && pressed == PART_APPS && (e->buttons & BUTTON_LEFT) &&
        e->y - apps_press_y >= 6) {
        pressed = PART_NOTHING;
        damage(panel_rect());
        if (popup.kind != POPUP_NONE)
            popup_close();
        windows_begin_move(lw, e->x, e->y);
        return true;
    }
    if (inside && klook_pointer(e, p != PART_NOTHING)) {
        if (hover != PART_NOTHING) {
            hover = PART_NOTHING;
            damage(panel_rect());
        }
        return true;
    }
    if (p != hover) {
        hover = p;
        damage(panel_rect());
    }
    if (p == PART_VOLUME && e->wheel != 0) {
        volume_wheel(e->wheel);
        return true;
    }
    if (!inside) {
        if (pressed != PART_NOTHING) {
            pressed = PART_NOTHING;
            damage(panel_rect());
        }
        return false;
    }
    bool down = (e->changed & e->buttons) != 0;
    if (down && (e->buttons & BUTTON_LEFT) && on_grip(e->x, e->y)) {
        drag_size = thickness();
        hover = pressed = PART_NOTHING;
        return true;
    }
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool right_up = (e->changed & BUTTON_RIGHT) && !(e->buttons & BUTTON_RIGHT);
    if (down) {
        if (e->buttons & BUTTON_LEFT) {
            pressed = p;
            apps_press_y = e->y;
            /* Did this press just close the part's own pop-up? */
            pressed_closed_it = p != PART_NOTHING && desktop.closed_by_press == part_popup(p) &&
                                desktop.closed_by_press != POPUP_NONE;
            damage(panel_rect());
        }
        return true;
    }
    if (left_up) {
        enum part was = pressed;
        bool closed_it = pressed_closed_it;
        pressed = PART_NOTHING;
        pressed_closed_it = false;
        damage(panel_rect());
        if (p != PART_NOTHING && p == was && !closed_it)
            activate_part(p);
    } else if (right_up) {
        struct gfx_rect bar = full_rect();
        menu_from_panel = true;
        switch (shape.edge) {
        case PANEL_EDGE_BOTTOM: bar_menu_open(e->x, bar.y - 2, true); break;
        case PANEL_EDGE_LEFT:   bar_menu_open(bar.x + bar.w + 2, e->y, false); break;
        case PANEL_EDGE_RIGHT:  bar_menu_open(bar.x - 240, e->y, false); break;
        default:                bar_menu_open(e->x, bar.y + bar.h + 2, false); break;
        }
    }
    return true;
}

/* ------------------------------------------------------------- ticks -- */

uint64_t panel_tick(void)
{
    static char last[48];
    char text[48];
    clock_text(text, sizeof text);
    if (strcmp(text, last) != 0) {
        strlcpy(last, text, sizeof last);
        damage(panel_rect());
    }
    /* The keyboard layout can change at any time (`keymap`, Settings):
     * look every two seconds. */
    static char last_layout[INPUT_LAYOUT_NAME_MAX];
    if (strcmp(layout_code(), last_layout) != 0) {
        strlcpy(last_layout, layout_code(), sizeof last_layout);
        damage(panel_rect());
    }
    int64_t seconds = 0;
    desktop_unix_time(&seconds);
    uint64_t next = (uint64_t)(60 - seconds % 60) * 1000;
    if (next > 2000)
        next = 2000;
    if (desktop_clock_seconds())
        next = 250;                     /* the seconds move: look often */
    /* Auto-hide: go once the pointer has been away HIDE_MS, and not
     * while a drop-down of the panel's is open. */
    if (shape.autohide) {
        if (hide_at != 0 && desktop.now >= hide_at && !own_popup_open()) {
            revealed = false;
            hide_at = 0;
        }
        autohide_settle();
        if (drawn_out && next > 200)
            next = 200;
    }
    return calendar_tick(next);
}
