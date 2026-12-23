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
#define PANEL_BACKGROUND    gfx_rgba(0x12, 0x12, 0x12, 0xB8)
#define PANEL_EDGE          gfx_rgba(0, 0, 0, 0x50)
#define PILL_BACKGROUND     gfx_rgba(255, 255, 255, 0x22)

enum part { PART_NOTHING, PART_APPS, PART_WINDOWS, PART_CLOCK, PART_TRAY, PART_KEYBOARD,
            PART_POWER, PART_BATTERY, PART_NETWORK, PART_VOLUME, PART_BELL, PART_DESKTOP };
#define PART_FIRST  PART_APPS
#define PART_LAST   PART_DESKTOP
#define DESKTOP_W   12          /* the show-desktop strip              */
#define GLYPH_W     30          /* the glyph buttons on the right      */
#define BATTERY_W   34          /* the battery: a little wider          */

static enum part hover, pressed;
/* The press closed this part's own pop-up: its release must not open it
 * again (clicking a button toggles its pop-up). */
static bool pressed_closed_it;

/* ------------------------------------------------------------- layout -- */

struct gfx_rect panel_rect(void)
{
    return gfx_rect_make(0, 0, desktop.width, PANEL_HEIGHT);
}

static struct gfx_rect pill(struct gfx_rect r)
{
    return gfx_rect_make(r.x, r.y + 3, r.w, r.h - 6);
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

static struct gfx_rect apps_rect(void)
{
    return gfx_rect_make(4, 0, gfx_text_width(desktop.font_bold, "Applications") + 22,
                         PANEL_HEIGHT);
}

#define ICONS_SHOWN 4

static struct gfx_rect windows_rect(void)
{
    struct gfx_rect a = apps_rect();
    int n = window_count();
    int32_t w;
    if (n == 0) {
        w = gfx_text_width(desktop.font, "No open apps") + 8 + 8 + 20;
    } else {
        int icons = n < ICONS_SHOWN ? n : ICONS_SHOWN;
        char count[8];
        snprintf(count, sizeof count, "%d", n);
        w = 16 + (icons - 1) * 12 + 7 + gfx_text_width(desktop.font_bold, count) + 8 + 8 + 20;
    }
    return gfx_rect_make(a.x + a.w + 4, 0, w, PANEL_HEIGHT);
}

struct gfx_rect panel_clock_rect(void)
{
    char text[48];
    clock_text(text, sizeof text);
    int32_t w = gfx_text_width(desktop.font_bold, text) + 24;
    return gfx_rect_make((desktop.width - w) / 2, 0, w, PANEL_HEIGHT);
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

static struct gfx_rect desktop_strip_rect(void)
{
    return gfx_rect_make(desktop.width - DESKTOP_W, 0, DESKTOP_W, PANEL_HEIGHT);
}

/* From the edge inwards: bell, sound, network, battery, power, keyboard,
 * tray. A part that isn't shown has no width and takes no room. */
static struct gfx_rect left_of(struct gfx_rect r, int32_t width, int32_t gap)
{
    if (width == 0)
        return gfx_rect_make(r.x, 0, 0, PANEL_HEIGHT);
    return gfx_rect_make(r.x - gap - width, 0, width, PANEL_HEIGHT);
}

static struct gfx_rect bell_rect(void)
{
    return left_of(desktop_strip_rect(), GLYPH_W, 4);
}

static struct gfx_rect volume_rect(void)
{
    return left_of(bell_rect(), volume_icon_shown() ? GLYPH_W : 0, 2);
}

static struct gfx_rect network_rect(void)
{
    return left_of(volume_rect(), net_icon_shown() ? GLYPH_W : 0, 2);
}

static struct gfx_rect battery_rect(void)
{
    return left_of(network_rect(), battery_icon_shown() ? BATTERY_W : 0, 2);
}

static struct gfx_rect power_rect(void)
{
    return left_of(battery_rect(), GLYPH_W, 2);
}

static struct gfx_rect keyboard_rect(void)
{
    int32_t w = gfx_text_width(desktop.font_small, layout_code()) + 12 + 18;
    return left_of(power_rect(), w, 2);
}

static struct gfx_rect tray_rect(void)
{
    return left_of(keyboard_rect(), 26, 2);
}

static struct gfx_rect part_rect(enum part p)
{
    switch (p) {
    case PART_APPS:    return apps_rect();
    case PART_WINDOWS: return windows_rect();
    case PART_CLOCK:   return panel_clock_rect();
    case PART_BELL:    return bell_rect();
    case PART_NETWORK: return network_rect();
    case PART_VOLUME:  return volume_rect();
    case PART_KEYBOARD: return keyboard_rect();
    case PART_TRAY:    return tray_rect();
    case PART_POWER:   return power_rect();
    case PART_BATTERY: return battery_rect();
    case PART_DESKTOP: return desktop_strip_rect();
    default:           return gfx_rect_make(0, 0, 0, 0);
    }
}

static enum part part_at(int32_t x, int32_t y)
{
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
static void draw_icon(struct gfx_surface *s, const struct icon *icon, int32_t x, int32_t y,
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

/* The power symbol: a ring open at the top, and a stroke into it. */
void draw_power_glyph(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    const float r = 5.5f, from = -0.95f, to = 4.1f;     /* radians; the gap is at the top */
    float px = cx + r * gfx_cos(from), py = cy + r * gfx_sin(from);
    for (int i = 1; i <= 16; i++) {
        float a = from + (to - from) * (float)i / 16.0f;
        float x = cx + r * gfx_cos(a), y = cy + r * gfx_sin(a);
        gfx_draw_line_smooth(s, px, py, x, y, 1.6f, color);
        px = x;
        py = y;
    }
    gfx_draw_line_smooth(s, cx, cy - 7.0f, cx, cy - 1.0f, 1.6f, color);
}

static void draw_part_background(struct gfx_surface *s, enum part p)
{
    if (p == PART_DESKTOP) {
        /* Windows 7's corner: set off by a line, lit under the pointer. */
        struct gfx_rect r = desktop_strip_rect();
        if (hover == p)
            gfx_fill_rect(s, r, gfx_rgba(255, 255, 255, pressed == p ? 0x3A : 0x26));
        gfx_draw_vline(s, r.x, r.y + 4, r.h - 8, gfx_rgba(255, 255, 255, 0x30));
        gfx_draw_vline(s, r.x - 1, r.y + 4, r.h - 8, gfx_rgba(0, 0, 0, 0x60));
        return;
    }
    struct gfx_rect r = pill(part_rect(p));
    if (p == PART_WINDOWS)
        gfx_fill_round_rect(s, r, PILL_RADIUS, PILL_BACKGROUND);
    if (hover == p || part_open(p))
        draw_flat_hover(s, r, PILL_RADIUS, pressed == p || part_open(p));
}

void panel_draw(struct gfx_surface *s)
{
    struct gfx_rect bar = panel_rect();
    if (gfx_rect_empty(gfx_rect_intersect(bar, s->clip)))
        return;
    gfx_fill_rect(s, bar, PANEL_BACKGROUND);
    gfx_draw_hline(s, bar.x, bar.y + bar.h - 1, bar.w, PANEL_EDGE);

    for (enum part p = PART_FIRST; p <= PART_LAST; p++)
        draw_part_background(s, p);

    gfx_draw_text_in(s, desktop.font_bold, apps_rect(), "Applications", GFX_ALIGN_CENTER,
                     FLAT_TEXT);

    /* The open apps: their icons overlapping, how many, and a chevron. */
    struct gfx_rect wr = windows_rect();
    int n = window_count();
    int32_t x = wr.x + 10;
    int32_t mid = wr.y + wr.h / 2;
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

    char clock[48];
    clock_text(clock, sizeof clock);
    gfx_draw_text_in(s, desktop.font_bold, panel_clock_rect(), clock, GFX_ALIGN_CENTER,
                     FLAT_TEXT);

    /* The right side: the tray's chevron, the layout in a little
     * outlined box, power, network, sound, the bell. */
    struct gfx_rect tr = tray_rect();
    draw_chevron(s, (float)tr.x + (float)tr.w / 2.0f, (float)mid + 0.5f,
                 popup.kind == POPUP_TRAY, FLAT_TEXT);
    if (tray_count() > 0)
        gfx_fill_circle(s, (float)tr.x + (float)tr.w / 2.0f, (float)mid + 7.5f, 1.5f, FLAT_TEXT);
    if (volume_icon_shown()) {
        struct gfx_rect vr = volume_rect();
        draw_speaker(s, (float)vr.x + (float)vr.w / 2.0f + 1.0f, (float)mid, FLAT_TEXT);
    }
    if (net_icon_shown()) {
        struct gfx_rect nr = network_rect();
        draw_net_glyph(s, (float)nr.x + (float)nr.w / 2.0f, (float)mid, FLAT_TEXT);
    }
    if (battery_icon_shown()) {
        struct gfx_rect br = battery_rect();
        draw_battery_glyph(s, (float)br.x + (float)br.w / 2.0f, (float)mid, FLAT_TEXT);
    }
    struct gfx_rect bl = bell_rect();
    float bx = (float)bl.x + (float)bl.w / 2.0f;
    draw_bell(s, bx, (float)mid, FLAT_TEXT);
    if (notify_unseen() > 0) {
        gfx_fill_circle(s, bx + 5.5f, (float)mid - 5.5f, 2.8f, gfx_rgb(0xFF, 0x5A, 0x4A));
    }
    struct gfx_rect kr = keyboard_rect();
    struct gfx_rect box = gfx_rect_make(kr.x + 9, mid - 8, kr.w - 18, 16);
    gfx_draw_round_rect(s, box, 4, 1, gfx_rgba(255, 255, 255, 0xB0));
    gfx_draw_text_in(s, desktop.font_small, box, layout_code(), GFX_ALIGN_CENTER, FLAT_TEXT);
    struct gfx_rect pr = power_rect();
    draw_power_glyph(s, (float)pr.x + (float)pr.w / 2.0f, (float)mid + 1.0f, FLAT_TEXT);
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
    int32_t x = anchor.x;
    if (x + WL_W > desktop.width - 4)
        x = desktop.width - 4 - WL_W;
    int32_t y = PANEL_HEIGHT + 4;
    int32_t h = wl_layout(x, y);
    while (h > desktop.height - y - 8 && wl.count > 0) {
        wl.count--;
        if (wl.windows > wl.count)
            wl.windows = wl.count;
        h = wl_layout(x, y);
    }
    if (wl.hover >= wl.count)
        wl.hover = -1;
    if (wl.selected >= wl.count)
        wl.selected = wl.count - 1;
    return gfx_rect_make(x, y, WL_W, h);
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
        if (current)
            gfx_fill_round_rect(s, b, 5, gfx_rgba(0, 0, 0, 0x50));
        if (wl.hover_mode == m)
            draw_flat_hover(s, b, 5, false);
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
    gfx_draw_hline(s, p.x + 10, p.y + WL_HEADER - 2, p.w - 20, gfx_rgba(0x80, 0x80, 0x80, 0x50));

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
        const struct icon *icon = w != NULL ? w->icon : icon_get(apps[e->app].icon);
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
            [PM_OPEN]  = { "Open", false, true },
            [PM_UNPIN] = { "Unpin from the panel", false, false },
        };
        menu_open(x, y, false, items, PM_COUNT, pinned_menu_chosen,
                  (void *)(uintptr_t)wl.entries[i].app);
        return;
    }
    bool can_new = w->app >= 0 && apps[w->app].internal == NULL;
    const struct menu_item items[WLM_COUNT] = {
        [WLM_SWITCH]    = { "Switch to", false, true },
        [WLM_MINIMIZE]  = { "Minimize", w->minimized, false },
        [WLM_NEW]       = { "New window", !can_new, false },
        [WLM_PIN]       = { app_pinned(w->app) ? "Unpin from the panel" : "Pin to the panel",
                            !app_pinnable(w->app), false },
        [WLM_SEPARATOR] = { NULL, false, false },
        [WLM_CLOSE]     = { "Close", false, false },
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
        settings_save(desktop.settings);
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
    default:           break;
    }
    damage(panel_rect());
}

/* The panel's parts by their stable names (the shell scene, and the
 * item list of the panel's settings to come): "apps", "windows",
 * "clock", "keyboard", "tray", "power", "battery", "bell", "network",
 * "volume", "desktop". False for an unknown name. */
bool panel_open_part(const char *name)
{
    static const struct { const char *name; enum part part; } names[] = {
        { "apps", PART_APPS }, { "windows", PART_WINDOWS }, { "clock", PART_CLOCK },
        { "keyboard", PART_KEYBOARD }, { "tray", PART_TRAY }, { "power", PART_POWER },
        { "battery", PART_BATTERY }, { "bell", PART_BELL }, { "network", PART_NETWORK },
        { "volume", PART_VOLUME }, { "desktop", PART_DESKTOP },
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strcmp(names[i].name, name) == 0) {
            activate_part(names[i].part);
            return true;
        }
    return false;
}

bool panel_pointer(const struct input_event *e)
{
    bool inside = gfx_rect_contains(panel_rect(), e->x, e->y);
    enum part p = inside ? part_at(e->x, e->y) : PART_NOTHING;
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
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool right_up = (e->changed & BUTTON_RIGHT) && !(e->buttons & BUTTON_RIGHT);
    if (down) {
        if (e->buttons & BUTTON_LEFT) {
            pressed = p;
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
        bar_menu_open(e->x, PANEL_HEIGHT + 2, false);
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
    return calendar_tick(next);
}
