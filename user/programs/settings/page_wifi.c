/*
 * page_wifi.c - Wi-Fi: the radio, the networks nearby, connecting with a
 * password, and the networks Kovalen remembers.
 *
 * WHERE IT COMES FROM (SYS_NET's NET_WIFI_* operations, abi/net.h)
 *   NET_WIFI_STATUS   what the adapter is doing: off, scanning,
 *                     connecting, checking the password, connected to
 *                     which network, the signal, why the last attempt
 *                     failed - and a `generation` that moves whenever any
 *                     of it does. Read once a second while the page is
 *                     shown; the rest is read again only when it moved.
 *   NET_WIFI_RESULTS  the networks heard, strongest first; model.c's
 *                     wifi_list_tidy() makes it one row per network name
 *                     (in use first, then saved ones)
 *   NET_WIFI_KNOWN    the saved networks: name, open or not, whether it
 *                     is joined by itself, its priority
 *   NET_INFO          the Wi-Fi adapter's address, router and DNS server
 *
 * WHAT IT CHANGES
 *   the radio         NET_WIFI_ENABLE: off is Kovalen's "airplane mode"
 *                     for Wi-Fi (the card stops sending; wired networking
 *                     is not affected); remembered from one start to
 *                     the next, for everyone (the kernel keeps it)
 *   Scan              NET_WIFI_SCAN: the results come in over a few
 *                     seconds; a spinner turns meanwhile
 *   Connect           NET_WIFI_CONNECT, with the password typed into a
 *                     sheet (8-63 characters or the 64-digit key, checked
 *                     here first: wifi_passphrase_problem) and whether to
 *                     remember the network. "Other Network..." does the
 *                     same for a network that hides its name.
 *   Disconnect        NET_WIFI_DISCONNECT: it then stays disconnected
 *                     until asked again (or the radio is switched on)
 *   a saved network   NET_WIFI_KNOWN_SET: joined by itself or only when
 *                     asked, and its priority (Low / Normal / High: of
 *                     the saved networks in range the highest is joined);
 *                     NET_WIFI_FORGET
 * Who may: root and the person logged in (the kernel answers -EPERM to
 * anyone else; the page says so).
 *
 * THE PASSWORD never leaves this page except into the kernel: the kernel
 * turns it into the WPA2 key at once (PBKDF2) and keeps only the key -
 * in memory, and for a remembered network in a file only root can read
 * (/home/root/Settings/wifi-networks, 0600). It is not written to any
 * log or setting. The page's copies are wiped as soon as the request is
 * made, and when the sheet closes.
 *
 * NEVER BLOCKING
 * NET_WIFI_CONNECT works out the key before it returns (a fraction of a
 * second), so it is not called from the click: the click closes the
 * sheet and shows "Connecting..."; work() makes the call on the next
 * step of the event loop. Everything after that - associating, the
 * handshake, DHCP - happens in the kernel and netk while the page keeps
 * drawing; tick() notices the outcome and says it in a toast.
 */
#include "settingsapp.h"

enum { ID_RADIO = 1, ID_SCAN, ID_JOIN, ID_DISCONNECT, ID_OTHER, ID_FORGET,
       ID_SHEET_NAME, ID_SHEET_PASSWORD, ID_SHEET_SHOW, ID_SHEET_REMEMBER, ID_SHEET_SECURITY,
       ID_SHEET_OK, ID_SHEET_CANCEL,
       ID_AUTO = 100,                   /* + the saved network's index      */
       ID_PRIORITY = 200 };             /* + the saved network's index      */

#define LIST_SHOWN   20                 /* rows of the scan list at most    */
#define SCAN_RETRY_MS 1000              /* busy connecting: ask again later */

static struct net_wifi_status wifi;
static bool have_device;                /* a Wi-Fi adapter Kovalen drives   */
static bool wifi_present_unsupported;   /* there is one, but no driver      */
static struct net_wifi_bss nearby[NET_WIFI_RESULTS_MAX];
static int nearby_count;
static struct net_wifi_known known[NET_WIFI_KNOWN_MAX];
static int known_count;
static struct net_adapter_info adapter;
static bool have_adapter;

/* Background work (work()). */
static struct net_wifi_connect request;
static bool request_pending;
static bool scan_wanted;
static uint64_t scan_retry_at;
/* A connection asked for: its outcome is told in a toast. */
static char watching[NET_WIFI_SSID_MAX + 1];
static uint64_t watch_since;
static bool watch_busy;                 /* it was seen connecting to it     */

/* The Connect sheet. */
static struct {
    bool              open;
    bool              hidden;           /* "Other Network...": name typed   */
    char              ssid[NET_WIFI_SSID_MAX + 1];
    uint32_t          security;         /* NET_WIFI_SEC_OPEN or _WPA2_PSK   */
    struct look_edit  name, password;   /* on name_text, password_text  */
    char              name_text[FIELD_MAX], password_text[FIELD_MAX];
    bool              show, remember;
    char              error[160];
} sheet = { .name = LOOK_EDIT_ON(sheet.name_text),
            .password = LOOK_EDIT_ON(sheet.password_text) };

/* Overwrite memory that held a password (`volatile`: the compiler may
 * not leave it out because nothing reads it afterwards). */
static void wipe(void *p, size_t n)
{
    volatile char *v = p;
    for (size_t i = 0; i < n; i++)
        v[i] = 0;
}

/* ------------------------------------------------------------ reading -- */

static void read_results(void)
{
    int n = wifi_results(nearby, NET_WIFI_RESULTS_MAX);
    n = n < 0 ? 0 : n > NET_WIFI_RESULTS_MAX ? NET_WIFI_RESULTS_MAX : n;
    nearby_count = wifi_list_tidy(nearby, n);
}

static void read_known(void)
{
    int n = wifi_known(known, NET_WIFI_KNOWN_MAX);
    known_count = n < 0 ? 0 : n > NET_WIFI_KNOWN_MAX ? NET_WIFI_KNOWN_MAX : n;
    for (int i = 0; i < known_count; i++)
        known[i].ssid[sizeof known[i].ssid - 1] = '\0';
}

static void read_adapter(void)
{
    have_adapter = false;
    struct net_adapter_info list[NET_ADAPTERS_MAX];
    long n = net_info(list, NET_ADAPTERS_MAX);
    for (long i = 0; i < n && i < NET_ADAPTERS_MAX; i++)
        if (list[i].index == wifi.adapter) {
            adapter = list[i];
            have_adapter = true;
        }
}

static void read_status(void)
{
    have_device = wifi_status(&wifi) == 0 && wifi.state != NET_WIFI_NO_DEVICE;
    wifi.ssid[sizeof wifi.ssid - 1] = '\0';
    wifi.device[sizeof wifi.device - 1] = '\0';
    wifi.message[sizeof wifi.message - 1] = '\0';
    struct net_status st;
    wifi_present_unsupported = !have_device && net_status(&st) == 0 &&
                               (st.flags & NET_STATUS_WIFI_PRESENT);
}

static bool radio_on(void)
{
    return have_device && wifi.state >= NET_WIFI_DISCONNECTED;
}

static void read_all(void)
{
    read_status();
    if (!have_device) {
        nearby_count = known_count = 0;
        return;
    }
    read_results();
    read_known();
    read_adapter();
}

static void say_error(int err, const char *what)
{
    if (err == -EPERM)
        app_toast(true, "Only the person logged in (or root) may change Wi-Fi.");
    else if (err == -ENETDOWN)
        app_toast(true, "Wi-Fi is off: switch it on first.");
    else if (err == -EINVAL)
        app_toast(true, "That %s was not accepted (the name, or the password: 8-63 "
                  "characters or a 64-digit key).", what);
    else
        app_toast(true, "Could not %s: %s.", what, error_name(err));
}

static void enter(void)
{
    read_all();
    /* Fresh results when the page opens (they also age in the kernel). */
    if (radio_on() && !(wifi.flags & NET_WIFI_FLAG_SCANNING)) {
        scan_wanted = true;
        scan_retry_at = 0;
    }
}

/* The outcome of a connection that was asked for, once it is known. */
static void watch_outcome(void)
{
    if (watching[0] == '\0')
        return;
    bool same = strcmp(wifi.ssid, watching) == 0;
    if (same && wifi.state >= NET_WIFI_CONNECTING)
        watch_busy = true;
    /* A failure from before the request doesn't count: only one after it
     * was seen trying (or, if that went too fast to see, a while later). */
    bool failed = (wifi.flags & NET_WIFI_FLAG_FAILED) && wifi.state < NET_WIFI_CONNECTING &&
                  (watch_busy || uptime_ms() - watch_since > 4000);
    if (wifi.state == NET_WIFI_CONNECTED && same && (wifi.flags & NET_WIFI_FLAG_ONLINE)) {
        app_toast(false, "Connected to %s.", watching);
        watching[0] = '\0';
    } else if (failed) {
        app_toast(true, "%s: %s.", watching, wifi_fail_text(wifi.reason));
        watching[0] = '\0';
    } else if (wifi.state < NET_WIFI_DISCONNECTED) {
        watching[0] = '\0';             /* switched off meanwhile */
    }
}

static bool tick(void)
{
    uint64_t before = wifi.generation;
    bool had = have_device;
    read_status();
    if (had != have_device || wifi.generation != before) {
        if (have_device) {
            read_results();
            read_known();
        }
        if (have_device)
            read_adapter();
        watch_outcome();
        return true;
    }
    /* The address comes a moment after the link (DHCP): the adapter's
     * entry changes without the Wi-Fi status moving. */
    if (have_device && wifi.state == NET_WIFI_CONNECTED) {
        struct net_adapter_info old = adapter;
        read_adapter();
        watch_outcome();
        return old.ipv4 != adapter.ipv4 || old.gateway != adapter.gateway;
    }
    return false;
}

static uint64_t work(uint64_t now)
{
    if (request_pending) {
        request_pending = false;
        int err = wifi_connect(&request);
        wipe(&request, sizeof request);
        if (err < 0) {
            watching[0] = '\0';
            say_error(err, "connect");
        }
        read_all();
        app_redraw();
    }
    if (scan_wanted && now >= scan_retry_at) {
        int err = radio_on() ? wifi_scan() : 0;
        if (err == -EBUSY) {
            scan_retry_at = now + SCAN_RETRY_MS;
            return scan_retry_at;
        }
        scan_wanted = false;
        if (err < 0 && err != -ENODEV)
            say_error(err, "scan");
        read_status();
        app_redraw();
    }
    return scan_wanted ? scan_retry_at : UINT64_MAX;
}

/* Ask for a connection: made on the next step (work()). */
static void connect_later(const char *ssid, size_t ssid_len, const char *passphrase,
                          bool save)
{
    wipe(&request, sizeof request);
    memcpy(request.ssid, ssid, ssid_len);
    request.ssid_len = (uint32_t)ssid_len;
    request.flags = save ? NET_WIFI_CONNECT_SAVE : 0;
    if (passphrase != NULL)
        strlcpy(request.passphrase, passphrase, sizeof request.passphrase);
    request_pending = true;
    size_t n = ssid_len < sizeof watching - 1 ? ssid_len : sizeof watching - 1;
    memcpy(watching, ssid, n);
    watching[n] = '\0';
    watch_since = uptime_ms();
    watch_busy = false;
    app_work_soon();
}

/* -------------------------------------------------------------- drawing -- */

/* Signal bars: four of them, `bars` lit, bottom-aligned at (x, bottom). */
static void draw_bars(struct gfx_surface *s, int32_t x, int32_t bottom, int bars, bool dim)
{
    for (int i = 0; i < 4; i++) {
        int32_t h = 4 + i * 3;
        uint32_t c = i < bars ? (dim ? COLOR_TEXT_3 : COLOR_TEXT) : COLOR_DISABLED;
        gfx_fill_round_rect(s, gfx_rect_make(x + i * 5, bottom - h, 3, h), 1, c);
    }
}

static const char *state_words(void)
{
    switch (wifi.state) {
    case NET_WIFI_UNAVAILABLE:  return "Unavailable";
    case NET_WIFI_STARTING:     return "Starting...";
    case NET_WIFI_OFF:          return "Off";
    case NET_WIFI_DISCONNECTED: return "On, not connected";
    case NET_WIFI_CONNECTING:   return "Connecting to";
    case NET_WIFI_HANDSHAKE:    return "Checking the password for";
    case NET_WIFI_CONNECTED:    return "Connected to";
    default:                    return "";
    }
}

static int32_t draw_missing(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    struct gfx_rect hero = gfx_rect_make(x, y, w, 0);
    y = draw_hero(s, x, y, w, ICON_WIFI, "No Wi-Fi adapter",
                  wifi_present_unsupported ? "This computer's Wi-Fi card has no Kovalen driver"
                                           : "Kovalen found no Wi-Fi card it can drive",
                  COLOR_TEXT_3);
    hero.h = y - hero.y;
    /* The search's words land on the card that says why. */
    static const char *const words[] = { "Wi-Fi", "Networks nearby", "Known networks",
                                         "Current network", "Other Network", "Signal",
                                         "Priority", "Join automatically", "Scan",
                                         "Disconnect" };
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++)
        anchor_add(words[i], hero);
    y = draw_note(s, x, y, w,
                  "Kovalen drives the Intel Wi-Fi 6 AX201 (open and WPA2-Personal networks). "
                  "Wired networks are on the Network page.");
    return y;
}

static int32_t draw_current(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    y = draw_heading(s, x, y, w, "Current network");
    char signal[64], security[48], channel[40], bssid[24], address[24], router[24], dns[24],
         status[64];
    int bars = wifi_bars(wifi.signal_dbm);
    snprintf(signal, sizeof signal, "%d dBm, %d of 4 bars (%u %%)", (int)wifi.signal_dbm, bars,
             (unsigned)wifi.quality);
    strlcpy(security, wifi_security_text(wifi.security), sizeof security);
    uint32_t mhz = 0;
    for (int i = 0; i < nearby_count; i++)
        if (nearby[i].flags & NET_WIFI_BSS_CURRENT)
            mhz = nearby[i].frequency_mhz;
    const char *band = wifi_band(mhz);
    if (band[0])
        snprintf(channel, sizeof channel, "%u (%s)", wifi.channel, band);
    else
        snprintf(channel, sizeof channel, "%u", wifi.channel);
    format_mac(wifi.bssid, bssid, sizeof bssid);
    bool ip = have_adapter && (adapter.flags & NET_ADAPTER_IPV4);
    format_ipv4(ip ? adapter.ipv4 : 0, address, sizeof address);
    format_ipv4(ip ? adapter.gateway : 0, router, sizeof router);
    format_ipv4(ip ? adapter.dns : 0, dns, sizeof dns);
    if (wifi.state == NET_WIFI_CONNECTED)
        strlcpy(status, ip ? "Connected" : "Connected, getting an address...", sizeof status);
    else
        strlcpy(status, wifi.state == NET_WIFI_HANDSHAKE ? "Checking the password..."
                                                          : "Connecting...", sizeof status);
    const char *labels[] = { "Network", "Status", "Signal", "Security", "Channel",
                             "Access point", "IPv4 address", "Router", "DNS server" };
    const char *values[] = { wifi.ssid, status, signal, security, channel, bssid, address,
                             router, dns };
    y = draw_table(s, x, y, w, labels, values, 9);
    int32_t bw = button_width("Disconnect") + 8;
    ui_button(s, gfx_rect_make(x + w - bw, y, bw, LOOK_BUTTON_H), ID_DISCONNECT, 0, "Disconnect",
              BUTTON_NORMAL, true);
    anchor_add("Disconnect", gfx_rect_make(x, y, w, LOOK_BUTTON_H));
    y += LOOK_BUTTON_H + 8;
    return y + GAP_SECTION - GAP_AFTER_CARD;
}

static int32_t draw_nearby(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    y = draw_heading(s, x, y, w, "Networks nearby");
    bool scanning = (wifi.flags & NET_WIFI_FLAG_SCANNING) || scan_wanted;
    int shown = nearby_count < LIST_SHOWN ? nearby_count : LIST_SHOWN;
    int rows = shown > 0 ? shown : 1;
    struct gfx_rect card = gfx_rect_make(x, y, w, 48 + rows * ROW_H);
    draw_card(s, card);
    anchor_add("Networks nearby", card);

    /* The head: how many, and Scan (a spinner while it looks). */
    char head[64];
    if (!radio_on())
        strlcpy(head, "Switch Wi-Fi on to look for networks", sizeof head);
    else if (scanning)
        strlcpy(head, "Looking for networks...", sizeof head);
    else
        snprintf(head, sizeof head, "%d network%s heard", nearby_count,
                 nearby_count == 1 ? "" : "s");
    int32_t bw = button_width("Scan") + 12;
    struct gfx_rect button = gfx_rect_make(x + w - CARD_PAD - bw, y + 9, bw, LOOK_BUTTON_H);
    ui_button(s, button, ID_SCAN, 0, "Scan", BUTTON_NORMAL, radio_on() && !scanning);
    anchor_add("Scan", gfx_rect_make(x, y, w, 48));
    int32_t tx = x + CARD_PAD;
    if (scanning && radio_on()) {
        draw_spinner(s, (float)tx + 8.0f, (float)y + 24.0f, 7.0f);
        tx += 24;
        app_animate();
    }
    gfx_draw_text_in(s, fonts.bold, gfx_rect_make(tx, y, button.x - 8 - tx, 48), head,
                     GFX_ALIGN_LEFT, COLOR_TEXT);
    y += 48;

    if (shown == 0) {
        draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
        draw_row(s, gfx_rect_make(x, y, w, ROW_H), radio_on() ? "None heard yet" : "Wi-Fi is off",
                 NULL, NULL);
        anchor_add("Signal", gfx_rect_make(x, y, w, ROW_H));
        y += ROW_H;
    }
    for (int i = 0; i < shown; i++) {
        const struct net_wifi_bss *b = &nearby[i];
        draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
        bool current = (b->flags & NET_WIFI_BSS_CURRENT) != 0;
        bool supported = (b->flags & NET_WIFI_BSS_SUPPORTED) != 0;
        draw_bars(s, x + CARD_PAD, y + ROW_H / 2 + 7, wifi_bars(b->signal_dbm), !supported);
        if (i == 0)
            anchor_add("Signal", gfx_rect_make(x, y, w, ROW_H));
        char detail[96];
        const char *band = wifi_band(b->frequency_mhz);
        snprintf(detail, sizeof detail, "%s%s%s%s%s", wifi_security_text(b->security),
                 band[0] ? " \xC2\xB7 " : "", band,
                 (b->flags & NET_WIFI_BSS_SAVED) ? " \xC2\xB7 saved" : "",
                 current ? " \xC2\xB7 in use" : "");
        const char *label = current ? "Disconnect" : "Connect";
        int32_t cw = button_width("Disconnect") + 8;
        draw_row(s, gfx_rect_make(x + 26, y, w - 26 - cw - 20, ROW_H), b->ssid, detail, NULL);
        bool busy = !current && watching[0] != '\0' && strcmp(watching, b->ssid) == 0 &&
                    wifi.state != NET_WIFI_CONNECTED;
        struct gfx_rect r = gfx_rect_make(x + w - CARD_PAD - cw, y + (ROW_H - LOOK_BUTTON_H) / 2,
                                          cw, LOOK_BUTTON_H);
        if (busy) {
            draw_spinner(s, (float)(r.x + r.w / 2), (float)(r.y + r.h / 2), 8.0f);
            app_animate();
        } else {
            ui_button(s, r, ID_JOIN, i, label, current ? BUTTON_NORMAL : BUTTON_PRIMARY,
                      supported || current);
        }
        y += ROW_H;
    }
    y = card.y + card.h + GAP_AFTER_CARD;
    int32_t ow = button_width("Other Network...") + 8;
    ui_button(s, gfx_rect_make(x + w - ow, y, ow, LOOK_BUTTON_H), ID_OTHER, 0, "Other Network...",
              BUTTON_NORMAL, radio_on());
    anchor_add("Other Network", gfx_rect_make(x, y, w, LOOK_BUTTON_H));
    y += LOOK_BUTTON_H + 8;
    if (nearby_count > shown) {
        char more[80];
        snprintf(more, sizeof more, "And %d more with a weaker signal.", nearby_count - shown);
        y = draw_note(s, x, y, w, more) + 8;
    }
    return y + GAP_SECTION - GAP_AFTER_CARD;
}

static int32_t draw_known(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    static const char *const priority_names[WIFI_PRIORITY_CHOICES] = { "Low", "Normal", "High" };
    y = draw_heading(s, x, y, w, "Known networks");
    int rows = known_count > 0 ? known_count : 1;
    struct gfx_rect card = gfx_rect_make(x, y, w, 32 + rows * 56);
    draw_card(s, card);
    anchor_add("Known networks", card);
    int32_t fw = button_width("Forget") + 8;
    int32_t seg_w = segmented_width(priority_names, WIFI_PRIORITY_CHOICES);
    int32_t right = x + w - CARD_PAD;
    int32_t forget_x = right - fw;
    int32_t switch_right = forget_x - 16;
    int32_t seg_right = switch_right - 40 - 16;
    /* Column heads. */
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(x + CARD_PAD, y, 200, 32), "Saved network",
                     GFX_ALIGN_LEFT, COLOR_TEXT_3);
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(seg_right - seg_w, y, seg_w, 32), "Priority",
                     GFX_ALIGN_CENTER, COLOR_TEXT_3);
    gfx_draw_text_in(s, fonts.small, gfx_rect_make(switch_right - 60, y, 80, 32), "Auto-join",
                     GFX_ALIGN_CENTER, COLOR_TEXT_3);
    anchor_add("Priority", gfx_rect_make(x, y, w, 32));
    anchor_add("Join automatically", gfx_rect_make(x, y, w, 32));
    y += 32;
    if (known_count == 0) {
        draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
        draw_row(s, gfx_rect_make(x, y + 6, w, ROW_H), "None saved",
                 "A network is remembered when you connect with \"Remember\" on", NULL);
        y += 56;
    }
    for (int i = 0; i < known_count; i++) {
        const struct net_wifi_known *k = &known[i];
        draw_separator(s, x + CARD_PAD, y, w - 2 * CARD_PAD);
        bool in_use = wifi.state >= NET_WIFI_CONNECTING && strcmp(wifi.ssid, k->ssid) == 0;
        bool automatic = !(k->flags & NET_WIFI_KNOWN_NO_AUTO);
        char detail[96];
        snprintf(detail, sizeof detail, "%s%s",
                 (k->flags & NET_WIFI_KNOWN_OPEN) ? "Open" : "WPA2, key saved",
                 in_use ? " \xC2\xB7 in use" : automatic ? "" : " \xC2\xB7 only when asked");
        draw_row(s, gfx_rect_make(x, y + 6, seg_right - seg_w - 12 - x, ROW_H), k->ssid, detail,
                 NULL);
        int32_t cy = y + 28;
        ui_segmented(s, seg_right, cy, ID_PRIORITY + i, priority_names, WIFI_PRIORITY_CHOICES,
                     wifi_priority_choice(NET_WIFI_KNOWN_PRIORITY(k->flags)), true);
        ui_switch(s, switch_right, cy, ID_AUTO + i, automatic, true);
        ui_button(s, gfx_rect_make(forget_x, cy - LOOK_BUTTON_H / 2, fw, LOOK_BUTTON_H),
                  ID_FORGET, i, "Forget", BUTTON_NORMAL, true);
        y += 56;
    }
    y = card.y + card.h + GAP_AFTER_CARD;
    y = draw_note(s, x, y, w,
                  "Of the saved networks in range, Kovalen joins the one with the highest "
                  "priority by itself (the strongest signal among equals) - at start-up, "
                  "and when the connection is lost. Auto-join off: only when you click "
                  "Connect. A password is kept only as the network key, in a file only "
                  "root can read; Forget deletes it.") + 8;
    return y + GAP_SECTION - GAP_AFTER_CARD;
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    if (!have_device)
        return draw_missing(s, x, y, w) - area.y;

    char title[96], line[160];
    uint32_t dot = COLOR_TEXT_3;
    if (wifi.state == NET_WIFI_CONNECTED) {
        snprintf(title, sizeof title, "%s", wifi.ssid);
        char address[24];
        format_ipv4(have_adapter && (adapter.flags & NET_ADAPTER_IPV4) ? adapter.ipv4 : 0,
                    address, sizeof address);
        snprintf(line, sizeof line, "Connected \xC2\xB7 %s \xC2\xB7 %s",
                 wifi_security_text(wifi.security),
                 (wifi.flags & NET_WIFI_FLAG_ONLINE) ? address : "getting an address...");
        dot = (wifi.flags & NET_WIFI_FLAG_ONLINE) ? COLOR_GOOD : COLOR_WARNING;
    } else if (wifi.state >= NET_WIFI_CONNECTING) {
        snprintf(title, sizeof title, "%s", wifi.ssid);
        snprintf(line, sizeof line, "%s...", wifi.state == NET_WIFI_HANDSHAKE
                                                 ? "Checking the password" : "Connecting");
        dot = COLOR_WARNING;
    } else {
        strlcpy(title, wifi.state == NET_WIFI_OFF ? "Wi-Fi is off" : "Not connected",
                sizeof title);
        if (wifi.message[0] && ((wifi.flags & NET_WIFI_FLAG_FAILED) ||
                                wifi.state == NET_WIFI_UNAVAILABLE))
            snprintf(line, sizeof line, "%s", wifi.message);
        else
            snprintf(line, sizeof line, "%s", wifi.device);
        if (wifi.state == NET_WIFI_UNAVAILABLE)
            dot = COLOR_DANGER;
    }
    struct gfx_rect hero = gfx_rect_make(x, y, w, 0);
    y = draw_hero(s, x, y, w, ICON_WIFI, title, line, dot);
    hero.h = y - hero.y;

    /* The radio. */
    struct gfx_rect card = gfx_rect_make(x, y, w, 56);
    draw_card(s, card);
    anchor_add("Wi-Fi", card);
    char detail[160];
    if (wifi.flags & NET_WIFI_FLAG_RFKILL)
        strlcpy(detail, "Switched off by the computer's Wi-Fi key or airplane-mode switch",
                sizeof detail);
    else if (wifi.state == NET_WIFI_OFF)
        strlcpy(detail, "Off: the card sends nothing (wired networking still works)",
                sizeof detail);
    else if (wifi.state >= NET_WIFI_CONNECTING)
        snprintf(detail, sizeof detail, "%s %s", state_words(), wifi.ssid);
    else
        snprintf(detail, sizeof detail, "%s \xC2\xB7 %s", state_words(), wifi.device);
    draw_row(s, gfx_rect_make(x, y, w - 60, 56), "Wi-Fi", detail, NULL);
    bool switchable = wifi.state >= NET_WIFI_OFF;
    ui_switch(s, x + w - CARD_PAD, y + 28, ID_RADIO, wifi.state != NET_WIFI_OFF, switchable);
    y += 56 + GAP_AFTER_CARD;
    if (wifi.flags & NET_WIFI_FLAG_FIRMWARE_MISSING)
        y = draw_note(s, x, y, w,
                      "The Wi-Fi firmware is not on the boot medium. On the computer that "
                      "builds Kovalen, run tools/fetch_firmware.sh and build the ISO again.")
            + 8;
    y += GAP_SECTION - GAP_AFTER_CARD;

    if (wifi.state >= NET_WIFI_CONNECTING)
        y = draw_current(s, x, y, w);
    else
        anchor_add("Current network", hero);
    anchor_add("Disconnect", hero);     /* (drawn again above when connected) */
    y = draw_nearby(s, x, y, w);
    y = draw_known(s, x, y, w);
    y = draw_note(s, x, y, w,
                  "Kovalen joins open and WPA2-Personal networks (WPA3-only and enterprise "
                  "networks are listed, but can't be joined yet). In the Terminal, 'wifi' "
                  "does the same; 'wifi log' shows what the driver did.");
    return y - area.y;
}

/* ------------------------------------------------------------ the sheet -- */

static void close_sheet(void)
{
    field_clear(&sheet.password);
    field_clear(&sheet.name);
    sheet.open = false;
    app_redraw();
}

static void open_sheet(const struct net_wifi_bss *b)
{
    field_clear(&sheet.password);
    field_clear(&sheet.name);
    memset(&sheet, 0, sizeof sheet);
    look_edit_init(&sheet.name, sheet.name_text, sizeof sheet.name_text, 0, "");
    look_edit_init(&sheet.password, sheet.password_text, sizeof sheet.password_text, 0, "");
    sheet.open = true;
    field_secret(&sheet.password, true);
    if (b == NULL) {
        sheet.hidden = true;
        sheet.security = NET_WIFI_SEC_WPA2_PSK;
        sheet.remember = true;
        control_focus(ID_SHEET_NAME, 0);
    } else {
        memcpy(sheet.ssid, b->ssid, b->ssid_len);
        sheet.ssid[b->ssid_len] = '\0';
        sheet.security = b->security;
        /* Remembering an open network means joining it by itself later:
         * not unless asked for. */
        sheet.remember = b->security != NET_WIFI_SEC_OPEN;
        if (b->security != NET_WIFI_SEC_OPEN)
            control_focus(ID_SHEET_PASSWORD, 0);
    }
}

static bool sheet_is_open(void)
{
    return sheet.open;
}

static void submit_sheet(void)
{
    const char *ssid = sheet.hidden ? sheet.name.text : sheet.ssid;
    size_t ssid_len = strlen(ssid);
    if (ssid_len == 0 || ssid_len > NET_WIFI_SSID_MAX) {
        strlcpy(sheet.error, "A network name has 1 to 32 characters.", sizeof sheet.error);
        app_redraw();
        return;
    }
    bool secure = sheet.security != NET_WIFI_SEC_OPEN;
    if (secure) {
        const char *problem = wifi_passphrase_problem(sheet.password.text, sheet.password.length);
        if (problem != NULL) {
            strlcpy(sheet.error, problem, sizeof sheet.error);
            app_redraw();
            return;
        }
    }
    connect_later(ssid, ssid_len, secure ? sheet.password.text : NULL, sheet.remember);
    close_sheet();
}

static void draw_sheet(struct gfx_surface *s, struct gfx_rect panel)
{
    bool secure = sheet.security != NET_WIFI_SEC_OPEN;
    int32_t height = 214 + (sheet.hidden ? 100 : 0) + (secure ? 110 : 40) +
                     (sheet.error[0] ? 44 : 0);
    char title[80];
    if (sheet.hidden)
        strlcpy(title, "Join Another Network", sizeof title);
    else
        snprintf(title, sizeof title, "Connect to %s", sheet.ssid);
    struct gfx_rect box = draw_sheet_box(s, panel, 440, height, title);
    int32_t x = box.x + 22, w = box.w - 44, y = box.y + 54;
    if (sheet.hidden) {
        gfx_draw_text(s, fonts.normal, x, y, "Network name", COLOR_TEXT_2);
        y += fonts.normal->line_height + 4;
        ui_field(s, gfx_rect_make(x, y, w, 32), ID_SHEET_NAME, &sheet.name,
                 "as the router calls it", true);
        y += 44;
        static const char *const kinds[] = { "Open", "WPA2-Personal" };
        gfx_draw_text(s, fonts.normal, x, y + 6, "Security", COLOR_TEXT_2);
        ui_segmented(s, x + w, y + 14, ID_SHEET_SECURITY, kinds, 2, secure ? 1 : 0, true);
        y += 44;
    }
    if (secure) {
        gfx_draw_text(s, fonts.normal, x, y, "Password", COLOR_TEXT_2);
        y += fonts.normal->line_height + 4;
        ui_field(s, gfx_rect_make(x, y, w, 32), ID_SHEET_PASSWORD, &sheet.password,
                 "8 to 63 characters", true);
        y += 44;
        gfx_draw_text(s, fonts.normal, x, y + 4, "Show password", COLOR_TEXT_2);
        ui_switch(s, x + w, y + 12, ID_SHEET_SHOW, sheet.show, true);
        y += 34;
    } else {
        y = draw_note(s, x - 2, y, w + 4,
                      "An open network: what this computer sends over it can be read by "
                      "anyone nearby.") + 4;
    }
    gfx_draw_text(s, fonts.normal, x, y + 4, "Remember this network", COLOR_TEXT_2);
    ui_switch(s, x + w, y + 12, ID_SHEET_REMEMBER, sheet.remember, true);
    y += 34;
    if (sheet.error[0])
        y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, w, 40), sheet.error,
                                   GFX_ALIGN_LEFT, COLOR_DANGER) + 6;
    y = draw_note(s, x - 2, y, w + 4,
                  secure ? "The password is turned into the network key at once and only "
                           "the key is kept; remembered, in a file only root can read."
                         : "Remembered networks are joined by themselves when in range.")
        + 8;
    int32_t ok_w = button_width("Connect") + 8, cancel_w = button_width("Cancel") + 8;
    int32_t right = x + w;
    ui_button(s, gfx_rect_make(right - ok_w, y, ok_w, 32), ID_SHEET_OK, 0, "Connect",
              BUTTON_PRIMARY, true);
    ui_button(s, gfx_rect_make(right - ok_w - 10 - cancel_w, y, cancel_w, 32), ID_SHEET_CANCEL,
              0, "Cancel", BUTTON_NORMAL, true);
}

static bool key(const struct input_event *e)
{
    if (!sheet.open || e->action == KEY_ACTION_RELEASE)
        return false;
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        if (controls.focus_id == ID_SHEET_NAME && sheet.security != NET_WIFI_SEC_OPEN) {
            control_focus(ID_SHEET_PASSWORD, 0);
            return true;
        }
        if (controls.focus_id == ID_SHEET_NAME || controls.focus_id == ID_SHEET_PASSWORD) {
            submit_sheet();
            return true;
        }
        return false;
    }
    bool used = false;
    if (controls.focus_id == ID_SHEET_NAME)
        used = field_key(&sheet.name, e);
    else if (controls.focus_id == ID_SHEET_PASSWORD)
        used = field_key(&sheet.password, e);
    if (used)
        sheet.error[0] = '\0';
    return used;
}

/* ------------------------------------------------------------ the clicks -- */

static void join(int i)
{
    if (i < 0 || i >= nearby_count)
        return;
    const struct net_wifi_bss *b = &nearby[i];
    if (b->flags & NET_WIFI_BSS_CURRENT) {
        int err = wifi_disconnect();
        if (err < 0)
            say_error(err, "disconnect");
        return;
    }
    if (!(b->flags & NET_WIFI_BSS_SUPPORTED)) {
        app_toast(true, "%s uses %s.", b->ssid, wifi_security_text(b->security));
        return;
    }
    if (b->flags & NET_WIFI_BSS_SAVED)
        connect_later(b->ssid, b->ssid_len, NULL, true);    /* the saved key */
    else
        open_sheet(b);
}

static void set_known(int i, uint32_t flags)
{
    struct net_wifi_known k = known[i];
    k.flags = flags;
    int err = wifi_known_set(&k);
    if (err < 0)
        say_error(err, "change the saved network");
    read_known();
}

static void activate(int id, int value)
{
    if (id >= ID_PRIORITY && id < ID_PRIORITY + known_count) {
        int i = id - ID_PRIORITY;
        if (value >= 0 && value < WIFI_PRIORITY_CHOICES)
            set_known(i, (known[i].flags & ~NET_WIFI_KNOWN_PRIORITY_MASK) |
                             wifi_priority_values[value] << NET_WIFI_KNOWN_PRIORITY_SHIFT);
        app_redraw();
        return;
    }
    if (id >= ID_AUTO && id < ID_AUTO + known_count) {
        int i = id - ID_AUTO;
        set_known(i, known[i].flags ^ NET_WIFI_KNOWN_NO_AUTO);
        app_redraw();
        return;
    }
    int err = 0;
    switch (id) {
    case ID_RADIO:
        err = wifi_enable(wifi.state == NET_WIFI_OFF);
        if (err < 0)
            say_error(err, "switch Wi-Fi");
        else if (wifi.state == NET_WIFI_OFF) {
            scan_wanted = true;             /* look as soon as it is on */
            scan_retry_at = uptime_ms() + SCAN_RETRY_MS;
            app_work_soon();
        }
        break;
    case ID_SCAN:
        scan_wanted = true;
        scan_retry_at = 0;
        app_work_soon();
        break;
    case ID_JOIN:
        join(value);
        break;
    case ID_DISCONNECT:
        err = wifi_disconnect();
        if (err < 0)
            say_error(err, "disconnect");
        watching[0] = '\0';
        break;
    case ID_OTHER:
        open_sheet(NULL);
        break;
    case ID_FORGET:
        if (value >= 0 && value < known_count) {
            char name[NET_WIFI_SSID_MAX + 1];
            strlcpy(name, known[value].ssid, sizeof name);
            err = wifi_forget(known[value].ssid, known[value].ssid_len);
            if (err < 0)
                say_error(err, "forget the network");
            else
                app_toast(false, "%s forgotten.", name);
        }
        break;
    case ID_SHEET_SHOW:
        sheet.show = !sheet.show;
        field_secret(&sheet.password, !sheet.show);
        break;
    case ID_SHEET_REMEMBER:
        sheet.remember = !sheet.remember;
        break;
    case ID_SHEET_SECURITY:
        sheet.security = value == 1 ? NET_WIFI_SEC_WPA2_PSK : NET_WIFI_SEC_OPEN;
        sheet.remember = value == 1;
        break;
    case ID_SHEET_OK:
        submit_sheet();
        return;
    case ID_SHEET_CANCEL:
        close_sheet();
        return;
    default:
        break;
    }
    read_all();
    app_redraw();
}

const struct page page_wifi = {
    .name = "Wi-Fi",
    .key = "wifi",
    .keywords = "Wi-Fi|Wireless=Wi-Fi|WLAN=Wi-Fi|Airplane mode=Wi-Fi|Radio=Wi-Fi|"
                "Networks nearby|Scan|SSID=Networks nearby|Connect=Networks nearby|"
                "Password=Networks nearby|WPA2=Networks nearby|Signal|"
                "Current network|Disconnect|Access point=Current network|"
                "Other Network|Hidden network=Other Network|Known networks|"
                "Saved networks=Known networks|Forget=Known networks|Priority|"
                "Join automatically|Auto-join=Join automatically|"
                "Auto-connect=Join automatically",
    .icon = ICON_WIFI,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .key_press = key,
    .tick = tick,
    .work = work,
    .sheet_open = sheet_is_open,
    .draw_sheet = draw_sheet,
    .close_sheet = close_sheet,
};
