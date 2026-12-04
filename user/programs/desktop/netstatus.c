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
 */
#include "desktop.h"

#define POLL_MS     1000
#define FLYOUT_W    320
#define ROW         22

static struct {
    bool                    known;      /* asked at least once             */
    struct net_status       status;
    uint64_t                next_poll;
} ns;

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
    return ns.known && (ns.status.state != NET_STATE_NO_ADAPTER || ns.status.unsupported > 0);
}

uint64_t net_status_tick(void)
{
    if (desktop.now < ns.next_poll)
        return ns.next_poll - desktop.now;
    ns.next_poll = desktop.now + POLL_MS;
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
            snprintf(text, sizeof text, "Wired network, address %s", address);
            notify("Connected", text, "info");
        } else if (now.state == NET_STATE_UNPLUGGED) {
            notify("Network cable unplugged", "You are offline.", "info");
        } else if (now.state == NET_STATE_NO_ADAPTER && before.state != NET_STATE_NO_ADAPTER) {
            notify("Network adapter gone", "You are offline.", "info");
        }
    }
    return POLL_MS;
}

/* Three boxes joined: the network. Unplugged: dim, with a cross. */
void draw_net_glyph(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    bool online = ns.status.state == NET_STATE_ONLINE;
    uint32_t c = online ? color : gfx_rgba(255, 255, 255, 0x80);
    gfx_draw_round_rect(s, gfx_rect_make((int32_t)cx - 3, (int32_t)cy - 8, 7, 6), 1, 1, c);
    gfx_draw_round_rect(s, gfx_rect_make((int32_t)cx - 9, (int32_t)cy + 3, 7, 6), 1, 1, c);
    gfx_draw_round_rect(s, gfx_rect_make((int32_t)cx + 3, (int32_t)cy + 3, 7, 6), 1, 1, c);
    gfx_draw_line_smooth(s, cx + 0.5f, cy - 2.0f, cx + 0.5f, cy + 0.5f, 1.4f, c);
    gfx_draw_line_smooth(s, cx - 5.5f, cy + 0.5f, cx + 6.5f, cy + 0.5f, 1.4f, c);
    gfx_draw_line_smooth(s, cx - 5.5f, cy + 0.5f, cx - 5.5f, cy + 3.0f, 1.4f, c);
    gfx_draw_line_smooth(s, cx + 6.5f, cy + 0.5f, cx + 6.5f, cy + 3.0f, 1.4f, c);
    if (ns.status.state == NET_STATE_UNPLUGGED || ns.status.state == NET_STATE_NO_ADAPTER) {
        uint32_t red = gfx_rgb(0xFF, 0x5A, 0x4A);
        gfx_draw_line_smooth(s, cx + 5.0f, cy - 9.0f, cx + 10.0f, cy - 4.0f, 1.6f, red);
        gfx_draw_line_smooth(s, cx + 10.0f, cy - 9.0f, cx + 5.0f, cy - 4.0f, 1.6f, red);
    } else if (ns.status.state == NET_STATE_LINK_UP) {
        for (int i = 0; i < 3; i++)            /* "..." getting an address */
            gfx_fill_circle(s, cx + 5.0f + (float)i * 3.0f, cy - 6.0f, 1.0f, color);
    }
}

/* ------------------------------------------------------------- flyout -- */

static struct net_adapter_info cards[4];
static int card_count;

static const char *state_text(uint32_t state)
{
    switch (state) {
    case NET_STATE_ONLINE:    return "Connected";
    case NET_STATE_LINK_UP:   return "Getting an address...";
    case NET_STATE_UNPLUGGED: return "Cable unplugged";
    default:                  return "No network adapter";
    }
}

static int32_t flyout_height(void)
{
    int32_t h = 52;
    for (int i = 0; i < card_count; i++)
        h += 4 * ROW + 30;
    if (card_count == 0)
        h += ROW;
    if (ns.status.unsupported > 0)
        h += 2 * ROW + 8;
    return h + 10;
}

static void row(struct gfx_surface *s, int32_t *y, const char *label, const char *value)
{
    struct gfx_rect p = popup.rect;
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(p.x + 18, *y, 110, ROW), label,
                     GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(p.x + 128, *y, p.w - 146, ROW), value,
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    *y += ROW;
}

static void net_flyout_draw(struct gfx_surface *s)
{
    struct gfx_rect p = popup.rect;
    draw_popup_shadow(s, p, 10);
    draw_flyout(s, p, 10);
    draw_net_glyph(s, (float)p.x + 28.0f, (float)p.y + 26.0f, FLAT_TEXT);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(p.x + 48, p.y + 10, 200, 20), "Network",
                     GFX_ALIGN_LEFT, FLAT_TEXT);
    gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(p.x + 48, p.y + 28, 240, 16),
                     state_text(ns.status.state), GFX_ALIGN_LEFT,
                     ns.status.state == NET_STATE_ONLINE ? gfx_rgb(0x7E, 0xD3, 0x8A)
                                                         : FLAT_TEXT_DIM);
    int32_t y = p.y + 52;
    for (int i = 0; i < card_count; i++) {
        const struct net_adapter_info *a = &cards[i];
        gfx_draw_hline(s, p.x + 14, y + 4, p.w - 28, gfx_rgba(0x80, 0x80, 0x80, 0x50));
        y += 10;
        gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(p.x + 18, y, p.w - 36, 20), a->name,
                         GFX_ALIGN_LEFT, FLAT_TEXT);
        y += 20;
        char text[48];
        bool link = (a->flags & NET_ADAPTER_LINK_UP) != 0;
        if (link)
            snprintf(text, sizeof text, "%u Mbit/s%s", a->speed_mbps,
                     (a->flags & NET_ADAPTER_FULL_DUPLEX) ? ", full duplex" : "");
        else
            strlcpy(text, "Cable unplugged", sizeof text);
        row(s, &y, "Link", text);
        format_ipv4(text, sizeof text, a->ipv4);
        row(s, &y, "Address", text);
        format_ipv4(text, sizeof text, a->gateway);
        row(s, &y, "Router", text);
        snprintf(text, sizeof text, "%02X:%02X:%02X:%02X:%02X:%02X", a->mac[0], a->mac[1],
                 a->mac[2], a->mac[3], a->mac[4], a->mac[5]);
        row(s, &y, "Hardware", text);
    }
    if (card_count == 0) {
        y += 6;
        gfx_draw_text_in(s, desktop.font, gfx_rect_make(p.x + 18, y, p.w - 36, ROW),
                         "LearnOS found no network card it can use.", GFX_ALIGN_LEFT,
                         FLAT_TEXT_DIM);
        y += ROW;
    }
    if (ns.status.unsupported > 0) {
        y += 8;
        const char *what = (ns.status.flags & NET_STATUS_WIFI_PRESENT) ? "Wi-Fi isn't supported yet:"
                                                                        : "No driver yet for:";
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(p.x + 18, y, p.w - 36, ROW), what,
                         GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        y += ROW - 4;
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(p.x + 18, y, p.w - 36, ROW),
                         ns.status.unsupported_name, GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
    }
}

static bool net_flyout_pointer(const struct input_event *e)
{
    (void)e;
    return true;
}

static bool net_flyout_key(const struct input_event *e)
{
    if (e->action != KEY_ACTION_RELEASE && e->key == KEY_ESCAPE)
        popup_close();
    return true;
}

static void net_flyout_closed(void)
{
    damage(bar_rect());
}

void net_flyout_toggle(struct gfx_rect anchor)
{
    if (popup.kind == POPUP_NETWORK) {
        popup_close();
        return;
    }
    int n = net_info(cards, sizeof cards / sizeof cards[0]);
    card_count = n < 0 ? 0 : n > 4 ? 4 : n;
    int32_t h = flyout_height();
    int32_t x = anchor.x + anchor.w / 2 - FLYOUT_W / 2;
    if (x + FLYOUT_W > desktop.width - 4)
        x = desktop.width - 4 - FLYOUT_W;
    if (x < 4)
        x = 4;
    struct popup p = {
        .kind = POPUP_NETWORK,
        .rect = gfx_rect_make(x, desktop.work.y + 4, FLYOUT_W, h),
        .draw = net_flyout_draw,
        .pointer = net_flyout_pointer,
        .key = net_flyout_key,
        .closed = net_flyout_closed,
    };
    popup_open(&p);
    damage(bar_rect());
}
