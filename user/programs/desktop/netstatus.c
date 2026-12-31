/*
 * netstatus.c - the network, as the panel shows it.
 *
 * Once a second the desktop asks the kernel how the network is
 * (SYS_NET's NET_STATUS, a few dozen bytes; its `generation` tells at a
 * glance whether anything changed). The panel draws an icon from it -
 * connected, a cable but no address yet, unplugged - and a click opens a
 * flyout with the details (NET_INFO): the card, the address, the router,
 * the speed. When the state changes, a notification says so: "Connected",
 * "Network cable unplugged".
 *
 * WI-FI
 * With a Wi-Fi adapter the flyout also has a Wi-Fi part (NET_WIFI_* of
 * SYS_NET): an on/off switch, what the adapter is doing (or why it
 * can't: "Firmware missing ...", the radio key, a failed password), and
 * the networks heard - signal bars, a lock for the ones with a password.
 * Click one: a password field and Connect (Enter works too), or
 * Disconnect / Forget for the one in use or a saved one. Opening the
 * flyout starts a scan (at most every 10 s). The password goes to the
 * kernel (which keeps only the key derived from it) and is wiped here at
 * once, and when the flyout closes. When Wi-Fi is the link in use, the
 * panel shows signal bars instead of the wired icon.
 */
#include "desktop.h"

#define POLL_MS     1000
#define FLYOUT_W    320
#define ROW         22

static struct {
    bool                    fixed;      /* net_use_fixed: never asked      */
    bool                    known;      /* asked at least once             */
    struct net_status       status;
    uint64_t                next_poll;
    bool                    wifi_known;
    struct net_wifi_status  wifi;
} ns;

static bool wifi_present(void)
{
    return ns.wifi_known && ns.wifi.state != NET_WIFI_NO_DEVICE;
}

/* The panel shows Wi-Fi bars when Wi-Fi is the link in use, or when it
 * is the only kind of adapter there is. */
static bool wifi_on_panel(void)
{
    if (!wifi_present())
        return false;
    if (ns.status.flags & NET_STATUS_WIFI_PRIMARY)
        return true;
    return ns.status.state != NET_STATE_ONLINE && ns.status.state != NET_STATE_LINK_UP &&
           ns.status.adapters <= 1;
}

static int bars_from_dbm(int dbm)
{
    return dbm >= -55 ? 4 : dbm >= -65 ? 3 : dbm >= -75 ? 2 : dbm >= -85 ? 1 : 0;
}

static void wifi_changed(const struct net_wifi_status *before, const struct net_wifi_status *now);
static void wifi_list_refresh(void);

static void format_ipv4(char *out, size_t size, uint32_t a)
{
    if (a == 0)
        strlcpy(out, "-", size);
    else
        snprintf(out, size, "%u.%u.%u.%u", (a >> 24) & 255u, (a >> 16) & 255u, (a >> 8) & 255u,
                 a & 255u);
}

bool net_icon_shown(void)
{
    return (ns.known && (ns.status.state != NET_STATE_NO_ADAPTER || ns.status.unsupported > 0)) ||
           wifi_present();
}

static void wifi_poll(void)
{
    if (ns.fixed)
        return;                         /* (no Wi-Fi in the fixed pictures) */
    struct net_wifi_status now;
    if (wifi_status(&now) < 0)
        return;                         /* a kernel without Wi-Fi ops */
    if (ns.wifi_known && now.generation == ns.wifi.generation)
        return;
    struct net_wifi_status before = ns.wifi;
    bool first = !ns.wifi_known;
    ns.wifi = now;
    ns.wifi_known = true;
    damage(bar_rect());
    if (!first)
        wifi_changed(&before, &now);
}

uint64_t net_status_tick(void)
{
    if (ns.fixed)
        return POLL_MS;
    if (desktop.now < ns.next_poll)
        return ns.next_poll - desktop.now;
    ns.next_poll = desk_beat_after(POLL_MS);    /* on the desktop's beat */
    wifi_poll();
    struct net_status now;
    if (net_status(&now) < 0)
        return POLL_MS;                 /* a kernel without networking */
    if (ns.known && now.generation == ns.status.generation)
        return POLL_MS;
    struct net_status before = ns.status;
    bool first = !ns.known;
    ns.status = now;
    ns.known = true;
    damage(bar_rect());
    if (popup.kind == POPUP_NETWORK)
        damage(popup.rect);
    /* Say what changed (not at start-up: it is just how things are). */
    if (!first && now.state != before.state) {
        char text[64];
        if (now.state == NET_STATE_ONLINE) {
            char address[20];
            format_ipv4(address, sizeof address, now.ipv4);
            snprintf(text, sizeof text, "%s, address %s",
                     (now.flags & NET_STATUS_WIFI_PRIMARY) ? "Wi-Fi" : "Wired network", address);
            notify_open("Connected", text, "info", NOTIFY_OPEN_COMMAND, "settings network");
        } else if (now.state == NET_STATE_UNPLUGGED && !wifi_present()) {
            notify_open("Network cable unplugged", "You are offline.", "info",
                        NOTIFY_OPEN_COMMAND, "settings network");
        } else if (now.state == NET_STATE_NO_ADAPTER && before.state != NET_STATE_NO_ADAPTER) {
            notify_open("Network adapter gone", "You are offline.", "info",
                        NOTIFY_OPEN_COMMAND, "settings network");
        }
    }
    return POLL_MS;
}

/* A small padlock (networks with a password). */
static void draw_lock(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    gfx_draw_circle(s, cx, cy - 2.5f, 2.6f, 1.2f, color);
    gfx_fill_rect(s, gfx_rect_make((int32_t)cx - 4, (int32_t)cy - 1, 8, 6), color);
}

/* The glyphs themselves are look/glyphs.c's (shared with the login
 * screen's corner row); here, which one and in what state. */
static void draw_wifi_glyph(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    const struct net_wifi_status *w = &ns.wifi;
    uint32_t dim = shell_track(0x40);           /* the bars not lit */
    bool connected = w->state == NET_WIFI_CONNECTED;
    bool busy = w->state == NET_WIFI_CONNECTING || w->state == NET_WIFI_HANDSHAKE ||
                w->state == NET_WIFI_STARTING || (connected && !(w->flags & NET_WIFI_FLAG_ONLINE));
    bool failed = w->state == NET_WIFI_UNAVAILABLE || (w->flags & NET_WIFI_FLAG_FAILED);
    glyph_wifi(s, cx, cy, 1.0f, glyph_wifi_lit(connected, w->quality), busy, failed, color, dim,
               gfx_rgb(0xFF, 0x5A, 0x4A));
}

/* Three boxes joined: the network. Unplugged: dim, with a cross. With
 * Wi-Fi in use: signal bars instead. */
void draw_net_glyph(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    if (wifi_on_panel()) {
        draw_wifi_glyph(s, cx, cy, color);
        return;
    }
    enum glyph_wired_state state =
        ns.status.state == NET_STATE_ONLINE ? GLYPH_WIRED_ONLINE
        : ns.status.state == NET_STATE_UNPLUGGED || ns.status.state == NET_STATE_NO_ADAPTER
            ? GLYPH_WIRED_UNPLUGGED : GLYPH_WIRED_LINK_UP;
    glyph_wired(s, cx, cy, 1.0f, state, color, shell_tint(0x80), gfx_rgb(0xFF, 0x5A, 0x4A));
}

/* ------------------------------------------------------------- flyout -- */

#define LIST_MAX    8       /* networks shown                               */
#define LIST_ROW    26
#define SCAN_EVERY  10000   /* ms: opening the flyout scans at most this often */

static struct net_adapter_info cards[4];
static int card_count;

enum hit_kind { HIT_NONE, HIT_TOGGLE, HIT_SCAN, HIT_ROW, HIT_FIELD, HIT_CONNECT,
                HIT_DISCONNECT, HIT_FORGET };
struct hit {
    enum hit_kind   kind;
    int             index;              /* HIT_ROW: which network          */
    struct gfx_rect rect;
};

static struct {
    struct net_wifi_bss list[LIST_MAX];
    int             count;
    int             selected;           /* in list, -1 = none              */
    char            selected_ssid[40];  /* to find it again after a refresh */
    struct text_box password;
    bool            field_focus;
    char            error[80];          /* what a click got back           */
    uint64_t        last_scan;
    struct hit      hits[32];
    int             hit_count;
    int             hover;              /* index in hits, -1 = none        */
    bool            pressed;
} wf = { .selected = -1, .hover = -1 };

static void wipe_password(void)
{
    volatile char *p = wf.password.text;
    for (size_t i = 0; i < sizeof wf.password.text; i++)
        p[i] = 0;
    text_box_clear(&wf.password);
}

static const char *wifi_state_text(const struct net_wifi_status *w)
{
    switch (w->state) {
    case NET_WIFI_UNAVAILABLE:  return "Unavailable";
    case NET_WIFI_STARTING:     return "Starting...";
    case NET_WIFI_OFF:          return "Off";
    case NET_WIFI_DISCONNECTED: return "Not connected";
    case NET_WIFI_CONNECTING:   return "Connecting...";
    case NET_WIFI_HANDSHAKE:    return "Checking the password...";
    case NET_WIFI_CONNECTED:
        return (w->flags & NET_WIFI_FLAG_ONLINE) ? "Connected" : "Getting an address...";
    default:                    return "";
    }
}

static const char *state_text(void)
{
    if ((ns.status.flags & NET_STATUS_WIFI_PRIMARY) && ns.status.state == NET_STATE_ONLINE)
        return "Connected (Wi-Fi)";
    switch (ns.status.state) {
    case NET_STATE_ONLINE:    return "Connected";
    case NET_STATE_LINK_UP:   return "Getting an address...";
    default: break;
    }
    if (wifi_present())
        return wifi_state_text(&ns.wifi);
    return ns.status.state == NET_STATE_UNPLUGGED ? "Cable unplugged" : "No network adapter";
}

static const char *security_text(uint32_t security)
{
    switch (security) {
    case NET_WIFI_SEC_WPA3_SAE:   return "WPA3 isn't supported yet";
    case NET_WIFI_SEC_ENTERPRISE: return "Enterprise (802.1X) isn't supported yet";
    case NET_WIFI_SEC_WEP:        return "WEP isn't supported (insecure)";
    case NET_WIFI_SEC_WPA1:       return "Old WPA (TKIP) isn't supported";
    default:                      return "This kind of network isn't supported";
    }
}

static bool is_current(const struct net_wifi_bss *b)
{
    if (b->flags & NET_WIFI_BSS_CURRENT)
        return true;
    return ns.wifi.state >= NET_WIFI_CONNECTING && strcmp(b->ssid, ns.wifi.ssid) == 0;
}

static bool needs_password(const struct net_wifi_bss *b)
{
    return b->security != NET_WIFI_SEC_OPEN && !(b->flags & NET_WIFI_BSS_SAVED);
}

static int sort_key(const struct net_wifi_bss *b)
{
    return (is_current(b) ? 1000 : 0) + b->signal_dbm;
}

/* The networks heard: the one in use first, then by signal; one entry
 * per name (the strongest access point). Hidden ones are left out. */
static void wifi_list_refresh(void)
{
    static struct net_wifi_bss all[NET_WIFI_RESULTS_MAX];
    int n = wifi_results(all, NET_WIFI_RESULTS_MAX);
    wf.count = 0;
    for (int i = 0; i < n && i < NET_WIFI_RESULTS_MAX; i++) {
        struct net_wifi_bss b = all[i];
        if (b.ssid_len == 0)
            continue;
        b.ssid[sizeof b.ssid - 1] = '\0';
        int same = -1;
        for (int k = 0; k < wf.count; k++)
            if (strcmp(wf.list[k].ssid, b.ssid) == 0)
                same = k;
        if (same >= 0) {
            if (b.signal_dbm > wf.list[same].signal_dbm || (b.flags & NET_WIFI_BSS_CURRENT))
                wf.list[same] = b;
            continue;
        }
        if (wf.count < LIST_MAX) {
            wf.list[wf.count++] = b;
        } else {                         /* full: replace the weakest */
            int weakest = 0;
            for (int k = 1; k < wf.count; k++)
                if (sort_key(&wf.list[k]) < sort_key(&wf.list[weakest]))
                    weakest = k;
            if (sort_key(&b) > sort_key(&wf.list[weakest]))
                wf.list[weakest] = b;
        }
    }
    for (int i = 1; i < wf.count; i++) {        /* insertion sort */
        struct net_wifi_bss b = wf.list[i];
        int key = sort_key(&b);
        int k = i - 1;
        while (k >= 0 && sort_key(&wf.list[k]) < key) {
            wf.list[k + 1] = wf.list[k];
            k--;
        }
        wf.list[k + 1] = b;
    }
    wf.selected = -1;
    for (int i = 0; i < wf.count && wf.selected_ssid[0]; i++)
        if (strcmp(wf.list[i].ssid, wf.selected_ssid) == 0)
            wf.selected = i;
    if (wf.selected < 0) {
        wf.selected_ssid[0] = '\0';
        wf.field_focus = false;
    }
}

/* ---- Layout: one pass that measures, records where to click and (given
 * a surface) draws, so drawing and clicking always agree. */

static struct gfx_rect P;               /* the flyout being laid out       */

static void add_hit(enum hit_kind kind, int index, struct gfx_rect r)
{
    if (wf.hit_count < (int)(sizeof wf.hits / sizeof wf.hits[0]))
        wf.hits[wf.hit_count++] = (struct hit){ kind, index, r };
}

static bool hovered(enum hit_kind kind, int index)
{
    return wf.hover >= 0 && wf.hover < wf.hit_count && wf.hits[wf.hover].kind == kind &&
           wf.hits[wf.hover].index == index;
}

static void pill_button(struct gfx_surface *s, struct gfx_rect r, const char *label,
                        bool primary, enum hit_kind kind)
{
    add_hit(kind, 0, r);
    if (s == NULL)
        return;
    bool hover = hovered(kind, 0);
    if (primary)
        gfx_fill_round_rect(s, r, r.h / 2,
                            hover ? gfx_mix(look.accent, gfx_rgb(255, 255, 255), 85) : look.accent);
    else
        shell_round_state(s, r, r.h / 2, hover ? SHELL_HOVER : SHELL_REST, hover ? 0x40 : 0x24,
                          true);
    gfx_draw_text_in(s, desktop.font, r, label, GFX_ALIGN_CENTER,
                     primary ? look.on_accent : FLAT_TEXT);
}

static void separator(struct gfx_surface *s, int32_t *y)
{
    if (s != NULL)
        gfx_draw_hline(s, P.x + 14, *y + 4, P.w - 28, look.separator);
    *y += 10;
}

static void small_line(struct gfx_surface *s, int32_t *y, const char *text, uint32_t color)
{
    if (s != NULL)
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(P.x + 18, *y, P.w - 36, 18), text,
                         GFX_ALIGN_LEFT, color);
    *y += 18;
}

static void row(struct gfx_surface *s, int32_t *y, const char *label, const char *value)
{
    if (s != NULL) {
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(P.x + 18, *y, 110, ROW), label,
                         GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(P.x + 128, *y, P.w - 146, ROW), value,
                         GFX_ALIGN_LEFT, FLAT_TEXT);
    }
    *y += ROW;
}

/* What the selected network offers: a password field, buttons, or why not. */
static void layout_selected(struct gfx_surface *s, int32_t *y, const struct net_wifi_bss *b)
{
    int32_t x = P.x + 18, w = P.w - 36;
    if (is_current(b)) {
        pill_button(s, gfx_rect_make(x, *y + 2, 100, 24), "Disconnect", false, HIT_DISCONNECT);
        if (b->flags & NET_WIFI_BSS_SAVED)
            pill_button(s, gfx_rect_make(x + 108, *y + 2, 80, 24), "Forget", false, HIT_FORGET);
        *y += 32;
        return;
    }
    if (!(b->flags & NET_WIFI_BSS_SUPPORTED)) {
        small_line(s, y, security_text(b->security), (look.dark ? gfx_rgb(0xFF, 0xB0, 0x80) : look.warning));
        *y += 6;
        return;
    }
    if (needs_password(b)) {
        struct gfx_rect f = gfx_rect_make(x, *y + 2, w - 96, 26);
        add_hit(HIT_FIELD, 0, f);
        if (s != NULL) {
            gfx_fill_round_rect(s, f, 6, look.high_contrast ? look.field : shell_tint(0x22));
            gfx_draw_round_rect(s, f, 6, 1, wf.field_focus ? FLAT_ACCENT
                                                           : shell_line(0x50));
            struct gfx_rect t = gfx_rect_make(f.x + 8, f.y, f.w - 16, f.h);
            if (wf.password.length == 0) {
                gfx_draw_text_in(s, desktop.font, t, "Password", GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
                if (wf.field_focus)
                    gfx_draw_vline(s, t.x, f.y + 6, f.h - 12, FLAT_TEXT);
            } else {                    /* dots, never the letters */
                int32_t n = (int32_t)wf.password.length, max = (t.w - 6) / 9;
                if (n > max)
                    n = max;
                for (int32_t i = 0; i < n; i++)
                    gfx_fill_circle(s, (float)t.x + 4.0f + (float)i * 9.0f,
                                    (float)f.y + (float)f.h / 2.0f, 3.0f, FLAT_TEXT);
                if (wf.field_focus)
                    gfx_draw_vline(s, t.x + n * 9 + 1, f.y + 6, f.h - 12, FLAT_TEXT);
            }
        }
        pill_button(s, gfx_rect_make(x + w - 88, *y + 3, 88, 24), "Connect", true, HIT_CONNECT);
        *y += 34;
        return;
    }
    pill_button(s, gfx_rect_make(x, *y + 2, 90, 24), "Connect", true, HIT_CONNECT);
    if (b->flags & NET_WIFI_BSS_SAVED)
        pill_button(s, gfx_rect_make(x + 98, *y + 2, 80, 24), "Forget", false, HIT_FORGET);
    *y += 32;
}

static void layout_wifi(struct gfx_surface *s, int32_t *y)
{
    const struct net_wifi_status *w = &ns.wifi;
    separator(s, y);
    /* "Wi-Fi", the device, Scan, and the on/off switch. */
    bool on = w->state != NET_WIFI_OFF;
    struct gfx_rect sw = gfx_rect_make(P.x + P.w - 18 - 38, *y + 3, 38, 20);
    add_hit(HIT_TOGGLE, 0, sw);
    bool can_scan = w->state >= NET_WIFI_DISCONNECTED;
    struct gfx_rect sc = gfx_rect_make(sw.x - 72, *y + 2, 64, 22);
    if (can_scan)
        add_hit(HIT_SCAN, 0, sc);
    if (s != NULL) {
        gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(P.x + 18, *y, 60, 26), "Wi-Fi",
                         GFX_ALIGN_LEFT, FLAT_TEXT);
        gfx_draw_text_in(s, desktop.font_small,
                         gfx_rect_make(P.x + 66, *y + 1, sc.x - P.x - 70, 26), w->device,
                         GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        gfx_fill_round_rect(s, sw, 10, on ? look.accent : shell_track(0x30));
        gfx_fill_circle(s, on ? (float)(sw.x + sw.w - 10) : (float)(sw.x + 10),
                        (float)sw.y + 10.0f, 7.0f, FLAT_TEXT);
        if (can_scan) {
            if (hovered(HIT_SCAN, 0))
                draw_flat_hover(s, sc, 6, wf.pressed);
            gfx_draw_text_in(s, desktop.font_small, sc,
                             (w->flags & NET_WIFI_FLAG_SCANNING) ? "Scanning" : "Scan",
                             GFX_ALIGN_CENTER, FLAT_TEXT);
        }
    }
    *y += 28;
    /* What it is doing, or why it can't. */
    bool failed = (w->flags & NET_WIFI_FLAG_FAILED) || w->state == NET_WIFI_UNAVAILABLE;
    uint32_t red = look.dark ? gfx_rgb(0xFF, 0x8A, 0x80) : look.danger;
    /* The name and the message are outside text (K778): shown only after
     * gfx_text_safe, in buffers that never cut a character. */
    char ssid[GFX_TEXT_SAFE_SIZE(sizeof w->ssid)], message[GFX_TEXT_SAFE_SIZE(sizeof w->message)];
    gfx_text_safe(w->ssid, sizeof w->ssid, ssid, sizeof ssid);
    gfx_text_safe(w->message, sizeof w->message, message, sizeof message);
    char text[sizeof ssid + 32];
    if (w->state == NET_WIFI_CONNECTED || w->state == NET_WIFI_CONNECTING ||
        w->state == NET_WIFI_HANDSHAKE)
        snprintf(text, sizeof text, "%s: %s", wifi_state_text(w), ssid);
    else
        strlcpy(text, wifi_state_text(w), sizeof text);
    small_line(s, y, text, w->state == NET_WIFI_CONNECTED ? (look.dark ? gfx_rgb(0x7E, 0xD3, 0x8A) : look.good)
                                                         : FLAT_TEXT_DIM);
    if (w->message[0] && (failed || w->state == NET_WIFI_STARTING))
        small_line(s, y, message, failed ? red : FLAT_TEXT_DIM);
    if (w->flags & NET_WIFI_FLAG_FIRMWARE_MISSING)
        small_line(s, y, "Run tools/fetch_firmware.sh and rebuild the ISO.", FLAT_TEXT_DIM);
    if (w->flags & NET_WIFI_FLAG_RFKILL)
        small_line(s, y, "Turn the radio on with the Wi-Fi key or switch.", FLAT_TEXT_DIM);
    if (wf.error[0])
        small_line(s, y, wf.error, red);
    *y += 4;
    if (w->state < NET_WIFI_DISCONNECTED)
        return;
    /* The networks. */
    if (wf.count == 0)
        small_line(s, y, (w->flags & NET_WIFI_FLAG_SCANNING) ? "Looking for networks..."
                                                            : "No networks heard yet.",
                   FLAT_TEXT_DIM);
    for (int i = 0; i < wf.count; i++) {
        const struct net_wifi_bss *b = &wf.list[i];
        struct gfx_rect r = gfx_rect_make(P.x + 8, *y, P.w - 16, LIST_ROW);
        add_hit(HIT_ROW, i, r);
        if (s != NULL) {
            /* high contrast: the chosen network has a white edge (its
             * row keeps white marks), the hovered one the hover face */
            if (i == wf.selected && look.high_contrast) {
                if (hovered(HIT_ROW, i))
                    draw_flat_hover(s, r, 6, false);
                gfx_draw_round_rect(s, r, 6, 2, look.text);
            } else if (i == wf.selected) {
                gfx_fill_round_rect(s, r, 6, shell_tint(0x18));
            } else if (hovered(HIT_ROW, i)) {
                draw_flat_hover(s, r, 6, false);
            }
            float mid = (float)r.y + (float)r.h / 2.0f;
            glyph_wifi_bars(s, (float)r.x + 20.0f, mid, 1.0f, bars_from_dbm(b->signal_dbm), FLAT_TEXT,
                           shell_track(0x40));
            if (b->security != NET_WIFI_SEC_OPEN)
                draw_lock(s, (float)r.x + 34.0f, mid, FLAT_TEXT_DIM);
            const char *note = is_current(b) ? wifi_state_text(w)
                             : !(b->flags & NET_WIFI_BSS_SUPPORTED) ? "Not supported"
                             : (b->flags & NET_WIFI_BSS_SAVED) ? "Saved" : "";
            int32_t note_w = note[0] ? gfx_text_width(desktop.font_small, note) + 8 : 0;
            char name[GFX_TEXT_SAFE_SIZE(sizeof b->ssid)];
            gfx_text_safe(b->ssid, sizeof b->ssid, name, sizeof name);
            gfx_draw_text_in(s, is_current(b) ? desktop.font_bold : desktop.font,
                             gfx_rect_make(r.x + 46, r.y, r.w - 52 - note_w, r.h), name,
                             GFX_ALIGN_LEFT, FLAT_TEXT);
            if (note[0])
                gfx_draw_text_in(s, desktop.font_small,
                                 gfx_rect_make(r.x + r.w - 6 - note_w, r.y, note_w, r.h), note,
                                 GFX_ALIGN_RIGHT, FLAT_TEXT_DIM);
        }
        *y += LIST_ROW;
        if (i == wf.selected)
            layout_selected(s, y, b);
    }
}

/* Lay out (and given s, draw) the flyout at P; returns its height. */
static int32_t layout(struct gfx_surface *s)
{
    wf.hit_count = 0;
    if (s != NULL) {
        draw_popup_shadow(s, P, 10);
        draw_flyout(s, P, 10);
        draw_net_glyph(s, (float)P.x + 28.0f, (float)P.y + 26.0f, FLAT_TEXT);
        gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(P.x + 48, P.y + 10, 200, 20),
                         "Network", GFX_ALIGN_LEFT, FLAT_TEXT);
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(P.x + 48, P.y + 28, 240, 16),
                         state_text(), GFX_ALIGN_LEFT,
                         ns.status.state == NET_STATE_ONLINE ? (look.dark ? gfx_rgb(0x7E, 0xD3, 0x8A) : look.good)
                                                             : FLAT_TEXT_DIM);
    }
    int32_t y = P.y + 52;
    if (wifi_present())
        layout_wifi(s, &y);
    int wired = 0;
    for (int i = 0; i < card_count; i++) {
        const struct net_adapter_info *a = &cards[i];
        if (a->flags & NET_ADAPTER_WIRELESS)
            continue;                   /* the Wi-Fi part covers it */
        wired++;
        separator(s, &y);
        if (s != NULL)
            gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(P.x + 18, y, P.w - 36, 20),
                             a->name, GFX_ALIGN_LEFT, FLAT_TEXT);
        y += 20;
        char text[48];
        if (a->flags & NET_ADAPTER_LINK_UP)
            snprintf(text, sizeof text, "%u Mbit/s%s", a->speed_mbps,
                     (a->flags & NET_ADAPTER_FULL_DUPLEX) ? ", full duplex" : "");
        else
            strlcpy(text, "Cable unplugged", sizeof text);
        row(s, &y, "Link", text);
        format_ipv4(text, sizeof text, a->ipv4);
        row(s, &y, "Address", text);
        format_ipv4(text, sizeof text, a->gateway);
        row(s, &y, "Router", text);
        if (a->flags & NET_ADAPTER_MAC_HIDDEN)
            strlcpy(text, "(root only)", sizeof text);
        else
            snprintf(text, sizeof text, "%02X:%02X:%02X:%02X:%02X:%02X", a->mac[0], a->mac[1],
                     a->mac[2], a->mac[3], a->mac[4], a->mac[5]);
        row(s, &y, "Hardware", text);
    }
    if (wired == 0 && !wifi_present()) {
        y += 6;
        if (s != NULL)
            gfx_draw_text_in(s, desktop.font, gfx_rect_make(P.x + 18, y, P.w - 36, ROW),
                             "Kovalen found no network card it can use.", GFX_ALIGN_LEFT,
                             FLAT_TEXT_DIM);
        y += ROW;
    }
    if (ns.status.unsupported > 0) {
        y += 8;
        small_line(s, &y, (ns.status.flags & NET_STATUS_WIFI_PRESENT) && !wifi_present()
                              ? "Wi-Fi isn't supported yet:" : "No driver yet for:",
                   FLAT_TEXT_DIM);
        small_line(s, &y, ns.status.unsupported_name, FLAT_TEXT_DIM);
    }
    return y - P.y + 10;
}

static void net_flyout_draw(struct gfx_surface *s)
{
    P = popup.rect;
    layout(s);
}

/* Something changed: lay out again, resize if needed, redraw. */
static void flyout_refresh(void)
{
    if (popup.kind != POPUP_NETWORK)
        return;
    damage(popup.rect);
    P = popup.rect;
    int32_t h = layout(NULL);
    if (h != popup.rect.h) {
        popup_resize(gfx_rect_make(popup.rect.x, popup.rect.y, popup.rect.w, h));
        P = popup.rect;
        layout(NULL);
    }
    damage(popup.rect);
}

static void wifi_changed(const struct net_wifi_status *before, const struct net_wifi_status *now)
{
    bool failed_now = (now->flags & NET_WIFI_FLAG_FAILED) &&
                      (!(before->flags & NET_WIFI_FLAG_FAILED) || before->reason != now->reason ||
                       strcmp(before->message, now->message) != 0);
    char message[GFX_TEXT_SAFE_SIZE(sizeof now->message)];   /* K778 */
    gfx_text_safe(now->message, sizeof now->message, message, sizeof message);
    if (failed_now && now->message[0])
        notify_open("Wi-Fi: not connected", message, "info", NOTIFY_OPEN_COMMAND,
                    "settings network/wifi");
    else if (now->state == NET_WIFI_UNAVAILABLE && before->state != NET_WIFI_UNAVAILABLE &&
             now->message[0])
        notify_open("Wi-Fi unavailable", message, "info", NOTIFY_OPEN_COMMAND,
                    "settings network/wifi");
    if (now->state != before->state)
        wf.error[0] = '\0';
    if (popup.kind == POPUP_NETWORK) {
        wifi_list_refresh();
        flyout_refresh();
    }
}

static void set_error(int err)
{
    const char *text;
    switch (err) {
    case -EPERM:    text = "Only the person logged in may change Wi-Fi."; break;
    case -EBUSY:    text = "Busy - try again in a moment."; break;
    case -EINVAL:   text = "That password can't be right (8-63 characters)."; break;
    case -ENETDOWN: text = "Wi-Fi is off."; break;
    case -ENODEV:   text = "The Wi-Fi adapter isn't working."; break;
    case -ENOENT:   text = "That network isn't there any more."; break;
    default:
        snprintf(wf.error, sizeof wf.error, "That didn't work (error %d).", err);
        return;
    }
    strlcpy(wf.error, text, sizeof wf.error);
}

static void wifi_connect_selected(void)
{
    if (wf.selected < 0 || wf.selected >= wf.count)
        return;
    const struct net_wifi_bss *b = &wf.list[wf.selected];
    if (!(b->flags & NET_WIFI_BSS_SUPPORTED))
        return;
    if (needs_password(b) && wf.password.length < 8) {
        strlcpy(wf.error, wf.password.length == 0 ? "Type the network's password."
                                                  : "Wi-Fi passwords have at least 8 characters.",
                sizeof wf.error);
        wf.field_focus = true;
        flyout_refresh();
        return;
    }
    static struct net_wifi_connect request;
    memset(&request, 0, sizeof request);
    size_t n = strlen(b->ssid);
    memcpy(request.ssid, b->ssid, n);
    request.ssid_len = (uint32_t)n;
    request.flags = NET_WIFI_CONNECT_SAVE;
    if (needs_password(b))
        memcpy(request.passphrase, wf.password.text, wf.password.length);
    int err = wifi_connect(&request);
    volatile uint8_t *p = (volatile uint8_t *)&request;     /* the password: gone */
    for (size_t i = 0; i < sizeof request; i++)
        p[i] = 0;
    wipe_password();
    wf.field_focus = false;
    if (err < 0)
        set_error(err);
    else
        wf.error[0] = '\0';
    ns.next_poll = 0;                   /* show "Connecting..." soon */
    flyout_refresh();
}

static void click(const struct hit *h)
{
    int err = 0;
    switch (h->kind) {
    case HIT_TOGGLE:
        err = wifi_enable(ns.wifi.state == NET_WIFI_OFF);
        break;
    case HIT_SCAN:
        err = wifi_scan();
        wf.last_scan = desktop.now;
        break;
    case HIT_ROW:
        if (wf.selected == h->index) {
            wf.selected = -1;
            wf.selected_ssid[0] = '\0';
            wf.field_focus = false;
        } else {
            const struct net_wifi_bss *b = &wf.list[h->index];
            wf.selected = h->index;
            strlcpy(wf.selected_ssid, b->ssid, sizeof wf.selected_ssid);
            wf.field_focus = needs_password(b) && !is_current(b) &&
                             (b->flags & NET_WIFI_BSS_SUPPORTED);
        }
        wipe_password();
        wf.error[0] = '\0';
        break;
    case HIT_FIELD:
        wf.field_focus = true;
        break;
    case HIT_CONNECT:
        wifi_connect_selected();
        return;
    case HIT_DISCONNECT:
        err = wifi_disconnect();
        break;
    case HIT_FORGET:
        if (wf.selected >= 0 && wf.selected < wf.count) {
            const char *ssid = wf.list[wf.selected].ssid;
            err = wifi_forget(ssid, strlen(ssid));
            if (err == 0)
                wf.list[wf.selected].flags &= (uint8_t)~NET_WIFI_BSS_SAVED;
        }
        break;
    default:
        break;
    }
    if (err < 0)
        set_error(err);
    ns.next_poll = 0;
    flyout_refresh();
}

static bool net_flyout_pointer(const struct input_event *e)
{
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    int at = -1;
    for (int i = 0; i < wf.hit_count; i++)
        if (gfx_rect_contains(wf.hits[i].rect, e->x, e->y))
            at = i;
    if (at != wf.hover || down || up) {
        wf.hover = at;
        wf.pressed = down;
        damage(popup.rect);
    }
    if (up && at >= 0) {
        struct hit h = wf.hits[at];
        click(&h);
    }
    return true;
}

static bool net_flyout_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    if (e->key == KEY_ESCAPE) {
        popup_close();
        return true;
    }
    if (!wf.field_focus)
        return true;
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        wifi_connect_selected();
        return true;
    }
    /* No copying a password out (Ctrl+C/X): only typing and editing. */
    if ((e->modifiers & MOD_CTRL) && (e->key == KEY_C || e->key == KEY_X))
        return true;
    if (text_box_key(&wf.password, e)) {
        if (wf.password.length > NET_WIFI_PASSPHRASE_MAX) {   /* 63, or a 64-digit hex key */
            wf.password.text[NET_WIFI_PASSPHRASE_MAX] = '\0';
            wf.password.length = NET_WIFI_PASSPHRASE_MAX;
            if (wf.password.cursor > wf.password.length)
                wf.password.cursor = wf.password.length;
        }
        wf.error[0] = '\0';
        flyout_refresh();
    }
    return true;
}

static void net_flyout_closed(void)
{
    wipe_password();
    wf.field_focus = false;
    wf.selected = -1;
    wf.selected_ssid[0] = '\0';
    wf.error[0] = '\0';
    wf.hover = -1;
    damage(bar_rect());
}

void net_use_fixed(void)
{
    memset(&ns, 0, sizeof ns);          /* no status asked: "No network adapter" */
    ns.fixed = true;
}

void net_flyout_toggle(struct gfx_rect anchor)
{
    if (popup.kind == POPUP_NETWORK) {
        popup_close();
        return;
    }
    int n = net_info(cards, sizeof cards / sizeof cards[0]);
    card_count = n < 0 ? 0 : n > 4 ? 4 : n;
    if (ns.fixed)
        for (int i = 0; i < card_count; i++) {
            /* What a lease gave, and the traffic so far: not the card's. */
            struct net_adapter_info *a = &cards[i];
            a->ipv4 = a->netmask = a->gateway = a->dns = a->lease_seconds = 0;
            a->flags &= ~(uint32_t)NET_ADAPTER_IPV4;
            a->rx_packets = a->rx_bytes = a->tx_packets = a->tx_bytes = 0;
            a->rx_dropped = a->tx_dropped = a->rx_errors = a->link_changes = 0;
        }
    wifi_poll();
    if (wifi_present()) {
        if (ns.wifi.state >= NET_WIFI_DISCONNECTED &&
            (wf.last_scan == 0 || desktop.now - wf.last_scan >= SCAN_EVERY)) {
            wifi_scan();                /* results arrive over the next seconds */
            wf.last_scan = desktop.now;
        }
        wifi_list_refresh();
    }
    int32_t x = anchor.x + anchor.w / 2 - FLYOUT_W / 2;
    if (x + FLYOUT_W > desktop.width - 4)
        x = desktop.width - 4 - FLYOUT_W;
    if (x < 4)
        x = 4;
    P = panel_flyout(anchor, x, FLYOUT_W, 100);
    P = panel_flyout(anchor, x, FLYOUT_W, layout(NULL));   /* now its height is known */
    layout(NULL);                       /* its rows, where it really is */
    struct popup p = {
        .kind = POPUP_NETWORK,
        .rect = P,
        .draw = net_flyout_draw,
        .pointer = net_flyout_pointer,
        .key = net_flyout_key,
        .closed = net_flyout_closed,
    };
    popup_open(&p);
    damage(bar_rect());
}
