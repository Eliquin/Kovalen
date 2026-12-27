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
 *                     dialog's system password box (8-63 characters or the 64-digit key, checked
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
 * made, when the dialog closes and when the page is left; kui wipes its
 * own copy after each frame (KUI_PASSWORD), and agents can't type in it.
 *
 * NEVER BLOCKING
 * NET_WIFI_CONNECT works out the key before it returns (a fraction of a
 * second), so it is not called from the click: the click closes the
 * dialog and shows "Connecting..."; work() makes the call on the next
 * step of the event loop. Everything after that - associating, the
 * handshake, DHCP - happens in the kernel and netk while the page keeps
 * drawing; tick() notices the outcome and says it in a toast.
 */
#include "settingsapp.h"

enum { ID_RADIO = 1, ID_SCAN, ID_JOIN, ID_DISCONNECT, ID_OTHER, ID_FORGET,
       ID_SHEET_NAME, ID_SHEET_PASSWORD, ID_SHEET_REMEMBER, ID_SHEET_SECURITY,
       ID_SHEET_OK, ID_SHEET_CANCEL,
       ID_AUTO,                         /* choice: the saved network's index */
       ID_PRIORITY };                   /* choice: its index * 4 + the level */

#define LIST_SHOWN   20                 /* rows of the scan list at most    */
#define SCAN_RETRY_MS 1000              /* busy connecting: ask again later */

static struct net_wifi_status wifi;
static bool have_device;                /* a Wi-Fi adapter Kovalen drives   */
static bool wifi_present_unsupported;   /* there is one, but no driver      */
static struct net_wifi_bss nearby[NET_WIFI_RESULTS_MAX];
static int nearby_count;
static struct net_wifi_known known[NET_WIFI_KNOWN_MAX];
static int known_count;
/* Network names and messages as shown (K778): a name is whatever bytes
 * the access point sends, so before anything shows or quotes it, it goes
 * through gfx_text_safe (bidirectional and invisible characters, controls
 * and bad UTF-8 become U+FFFD). The bytes themselves stay for connecting
 * and forgetting. */
#define SHOWN_NAME GFX_TEXT_SAFE_SIZE(sizeof nearby[0].ssid)
static char nearby_shown[NET_WIFI_RESULTS_MAX][SHOWN_NAME];
static char known_shown[NET_WIFI_KNOWN_MAX][GFX_TEXT_SAFE_SIZE(sizeof known[0].ssid)];
static char wifi_shown[GFX_TEXT_SAFE_SIZE(sizeof wifi.ssid)];
static char message_shown[GFX_TEXT_SAFE_SIZE(sizeof wifi.message)];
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

/* The Connect dialog. */
static struct {
    bool     open;
    bool     hidden;                    /* "Other Network...": name typed   */
    char     ssid[NET_WIFI_SSID_MAX + 1];
    uint32_t security;                  /* NET_WIFI_SEC_OPEN or _WPA2_PSK   */
    char     name_text[NET_WIFI_SSID_MAX + 1];
    char     password_text[72];         /* 63 characters or the 64-digit key */
    bool     remember;
    char     error[160];
} sheet;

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
    for (int i = 0; i < nearby_count; i++)
        gfx_text_safe(nearby[i].ssid, sizeof nearby[i].ssid, nearby_shown[i], SHOWN_NAME);
}

static void read_known(void)
{
    int n = wifi_known(known, NET_WIFI_KNOWN_MAX);
    known_count = n < 0 ? 0 : n > NET_WIFI_KNOWN_MAX ? NET_WIFI_KNOWN_MAX : n;
    for (int i = 0; i < known_count; i++) {
        known[i].ssid[sizeof known[i].ssid - 1] = '\0';
        gfx_text_safe(known[i].ssid, sizeof known[i].ssid, known_shown[i], sizeof known_shown[i]);
    }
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
    gfx_text_safe(wifi.ssid, sizeof wifi.ssid, wifi_shown, sizeof wifi_shown);
    gfx_text_safe(wifi.message, sizeof wifi.message, message_shown, sizeof message_shown);
    struct net_status st;
    wifi_present_unsupported = !have_device && net_status(&st) == 0 &&
                               (st.flags & NET_STATUS_WIFI_PRESENT);
}

static bool radio_on(void)
{
    return have_device && wifi.state >= NET_WIFI_DISCONNECTED;
}

/* The selftest's Wi-Fi (wifi_test_feed): shown as if it came from the
 * kernel, through the same gfx_text_safe steps. */
static struct {
    bool on;
    struct net_wifi_status status;
    struct net_wifi_bss list[NET_WIFI_RESULTS_MAX];
    int count;
    struct net_wifi_known saved[NET_WIFI_KNOWN_MAX];
    int saved_count;
} fed;

void wifi_test_feed(const struct net_wifi_status *status, const struct net_wifi_bss *list,
                    int count, const struct net_wifi_known *saved, int saved_count)
{
    fed.on = status != NULL;
    if (!fed.on)
        return;
    fed.status = *status;
    fed.count = count < 0 ? 0 : count > NET_WIFI_RESULTS_MAX ? NET_WIFI_RESULTS_MAX : count;
    memcpy(fed.list, list, (size_t)fed.count * sizeof list[0]);
    fed.saved_count = saved_count < 0 ? 0
                    : saved_count > NET_WIFI_KNOWN_MAX ? NET_WIFI_KNOWN_MAX : saved_count;
    memcpy(fed.saved, saved, (size_t)fed.saved_count * sizeof saved[0]);
}

static bool read_fed(void)
{
    if (!fed.on)
        return false;
    wifi = fed.status;
    have_device = true;
    wifi.ssid[sizeof wifi.ssid - 1] = '\0';
    wifi.message[sizeof wifi.message - 1] = '\0';
    gfx_text_safe(wifi.ssid, sizeof wifi.ssid, wifi_shown, sizeof wifi_shown);
    gfx_text_safe(wifi.message, sizeof wifi.message, message_shown, sizeof message_shown);
    memcpy(nearby, fed.list, (size_t)fed.count * sizeof fed.list[0]);
    nearby_count = wifi_list_tidy(nearby, fed.count);
    for (int i = 0; i < nearby_count; i++)
        gfx_text_safe(nearby[i].ssid, sizeof nearby[i].ssid, nearby_shown[i], SHOWN_NAME);
    memcpy(known, fed.saved, (size_t)fed.saved_count * sizeof fed.saved[0]);
    known_count = fed.saved_count;
    for (int i = 0; i < known_count; i++) {
        known[i].ssid[sizeof known[i].ssid - 1] = '\0';
        gfx_text_safe(known[i].ssid, sizeof known[i].ssid, known_shown[i], sizeof known_shown[i]);
    }
    return true;
}

static void read_all(void)
{
    if (read_fed())
        return;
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
    if (fed.on)
        return false;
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

/* ----------------------------------------------------------------- view -- */

/* Signal bars: four of them, `bars` lit (a painter; user = bars | dim<<3,
 * one painter per look so the version never needs to move). */
static void paint_bars(void *user, struct gfx_surface *s, struct gfx_rect r,
                       const struct kui_theme *theme, uint32_t scale)
{
    unsigned v = (unsigned)(uintptr_t)user;
    int bars = (int)(v & 7);
    bool dim = (v & 8) != 0;
    uint32_t on = kui_theme_color(theme, dim ? KUI_C_TEXT_3 : KUI_C_TEXT);
    uint32_t off = kui_theme_color(theme, KUI_C_CARD_BORDER);
    int32_t unit = (int32_t)(scale >= 100 ? scale / 100 : 1);
    int32_t bw = 3 * unit, step = 5 * unit;
    int32_t left = r.x + (r.w - (3 * step + bw)) / 2, bottom = r.y + r.h - 3 * unit;
    for (int i = 0; i < 4; i++) {
        int32_t h = (4 + i * 3) * unit;
        gfx_fill_round_rect(s, gfx_rect_make(left + i * step, bottom - h, bw, h), 1,
                            i < bars ? on : off);
    }
}

static struct kui_painter bar_painters[16];

static void bars(kui_ui *ui, int count, bool dim)
{
    unsigned v = (unsigned)(count < 0 ? 0 : count > 4 ? 4 : count) | (dim ? 8u : 0u);
    struct kui_painter *p = &bar_painters[v];
    p->paint = paint_bars;
    p->user = (void *)(uintptr_t)v;
    p->version = 1;
    char name[24];
    snprintf(name, sizeof name, "Signal %u of 4", v & 7);
    kui_custom(ui, .key = kui_key("bars"), .painter = p, .width = KUI_FIXED(22),
               .height = KUI_FIXED(18), .name = name);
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

/* No adapter: the hero and a card saying what each part of the page
 * would show, so a search for "Scan" or "Known networks" lands on the
 * reason there is none instead of nowhere. */
static void view_missing(kui_ui *ui)
{
    part_hero(ui, ICON_WIFI, "No Wi-Fi adapter",
              wifi_present_unsupported ? "This computer's Wi-Fi card has no Kovalen driver"
                                       : "Kovalen found no Wi-Fi card it can drive", DOT_GREY);
    static const char *const rows[][2] = {
        { "Wi-Fi", "Off: there is no card to switch on" },
        { "Networks nearby", "Heard by the card" },
        { "Scan", "Looks for networks with the card" },
        { "Current network", "Joined with the card" },
        { "Known networks", "Joined by themselves when in range" },
    };
    part_card_open(ui, "missing");
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        if (i > 0)
            part_line(ui);
        part_value(ui, rows[i][0], rows[i][1], "No adapter");
    }
    part_close(ui);
    part_note(ui, "Kovalen drives the Intel Wi-Fi 6 AX201 (open and WPA2-Personal networks). "
                  "Wired networks are on the Ethernet page.");
}

static void view_current(kui_ui *ui)
{
    part_heading(ui, "Current network");
    char signal[64], security[48], channel[40], bssid[24], address[24], router[24], dns[24],
         status[64];
    int b = wifi_bars(wifi.signal_dbm);
    snprintf(signal, sizeof signal, "%d dBm, %d of 4 bars (%u %%)", (int)wifi.signal_dbm, b,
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
    part_card_open(ui, "current");
    part_action(ui, wifi_shown, status, "Disconnect", ID_DISCONNECT, 0, PART_NORMAL, true);
    part_line(ui);
    const char *const labels[] = { "Signal", "Security", "Channel", "Access point",
                                   "IPv4 address", "Router", "DNS server" };
    const char *const values[] = { signal, security, channel, bssid, address, router, dns };
    for (int i = 0; i < 7; i++) {
        if (i > 0)
            part_line(ui);
        part_value(ui, labels[i], NULL, values[i]);
    }
    part_close(ui);
}

static void view_nearby(kui_ui *ui)
{
    bool scanning = (wifi.flags & NET_WIFI_FLAG_SCANNING) || scan_wanted;
    int shown = nearby_count < LIST_SHOWN ? nearby_count : LIST_SHOWN;
    part_heading(ui, "Networks nearby");
    part_card_open(ui, "nearby");
    char head[64];
    if (!radio_on())
        strlcpy(head, "Switch Wi-Fi on to look for networks", sizeof head);
    else if (scanning)
        strlcpy(head, "Looking for networks...", sizeof head);
    else
        snprintf(head, sizeof head, "%d network%s heard", nearby_count,
                 nearby_count == 1 ? "" : "s");
    part_row_open(ui, "Scan", head);
    if (scanning && radio_on())
        kui_spinner(ui, .key = kui_key("busy"), .name = "Scanning");
    kui_button(ui, "Scan", .key = kui_key("ctl"), .msg = PM(ID_SCAN),
               .flags = radio_on() && !scanning ? 0 : KUI_DISABLED);
    kui_button(ui, "Other Network...", .key = kui_key("other"), .msg = PM(ID_OTHER),
               .name = "Join a network that hides its name",
               .flags = radio_on() ? 0 : KUI_DISABLED);
    part_close(ui);
    for (int i = 0; i < shown; i++) {
        const struct net_wifi_bss *b = &nearby[i];
        part_line(ui);
        bool current = (b->flags & NET_WIFI_BSS_CURRENT) != 0;
        bool supported = (b->flags & NET_WIFI_BSS_SUPPORTED) != 0;
        char detail[96];
        const char *band = wifi_band(b->frequency_mhz);
        snprintf(detail, sizeof detail, "%s%s%s%s%s", wifi_security_text(b->security),
                 band[0] ? ", " : "", band, (b->flags & NET_WIFI_BSS_SAVED) ? ", saved" : "",
                 current ? ", in use" : "");
        bool busy = !current && watching[0] != '\0' && strcmp(watching, b->ssid) == 0 &&
                    wifi.state != NET_WIFI_CONNECTED;
        /* A network's name can be anything (even empty or repeated):
         * the row is keyed by its place, its label is what it says. */
        kui_row(ui, KUI_KEY_N("net", (uint64_t)i), .width = KUI_GROW, .gap = 12,
                .min_height = 48, .align_y = KUI_CENTER,
                .pad = { .left = 14, .right = 14, .top = 6, .bottom = 6 },
                .name = b->ssid[0] ? nearby_shown[i] : "A network") {
            bars(ui, wifi_bars(b->signal_dbm), !supported);
            kui_column(ui, .width = KUI_GROW, .gap = 2) {
                kui_text(ui, b->ssid[0] ? nearby_shown[i] : "(no name)", .flags = KUI_WRAP,
                         .width = KUI_GROW);
                kui_text(ui, detail, .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_3), .flags = KUI_WRAP,
                         .width = KUI_GROW);
            }
            if (busy)
                kui_spinner(ui, .key = kui_key("busy"), .name = "Connecting");
            else
                kui_button(ui, current ? "Disconnect" : "Connect", .key = kui_key("ctl"),
                           .msg = PMC(ID_JOIN, i),
                           .variant = current ? KUI_BUTTON_NORMAL : KUI_BUTTON_PRIMARY,
                           .flags = supported || current ? 0 : KUI_DISABLED);
        }
    }
    if (shown == 0) {
        part_line(ui);
        part_value(ui, radio_on() ? "None heard yet" : "Wi-Fi is off", NULL, NULL);
    }
    part_close(ui);
    if (nearby_count > shown) {
        char more[80];
        snprintf(more, sizeof more, "And %d more with a weaker signal.", nearby_count - shown);
        part_note(ui, more);
    }
}

static void view_known(kui_ui *ui)
{
    static const char *const priority_names[WIFI_PRIORITY_CHOICES] = { "Low", "Normal", "High" };
    part_heading(ui, "Known networks");
    part_card_open(ui, "known");
    if (known_count == 0)
        part_value(ui, "None saved",
                   "A network is remembered when you connect with \"Remember\" on", NULL);
    for (int i = 0; i < known_count; i++) {
        const struct net_wifi_known *k = &known[i];
        if (i > 0)
            part_line(ui);
        bool in_use = wifi.state >= NET_WIFI_CONNECTING && strcmp(wifi.ssid, k->ssid) == 0;
        bool automatic = !(k->flags & NET_WIFI_KNOWN_NO_AUTO);
        char detail[96];
        snprintf(detail, sizeof detail, "%s%s",
                 (k->flags & NET_WIFI_KNOWN_OPEN) ? "Open" : "WPA2, key saved",
                 in_use ? ", in use" : automatic ? "" : ", only when asked");
        kui_column(ui, KUI_KEY_N("saved", (uint64_t)i), .width = KUI_GROW, .gap = 6,
                   .pad = { .left = 14, .right = 14, .top = 8, .bottom = 8 },
                   .name = known_shown[i]) {
            kui_row(ui, .width = KUI_GROW, .gap = 12, .align_y = KUI_CENTER) {
                kui_column(ui, .width = KUI_GROW, .gap = 2) {
                    kui_text(ui, known_shown[i], .flags = KUI_WRAP, .width = KUI_GROW);
                    kui_text(ui, detail, .font = KUI_FONT(KUI_F_CAPTION),
                             .color = KUI_TOKEN(KUI_C_TEXT_3));
                }
                kui_button(ui, "Forget", .key = kui_key("forget"), .msg = PMC(ID_FORGET, i));
            }
            kui_row(ui, .width = KUI_GROW, .gap = 12, .align_y = KUI_CENTER) {
                kui_text(ui, "Priority", .color = KUI_TOKEN(KUI_C_TEXT_2));
                int chosen = wifi_priority_choice(NET_WIFI_KNOWN_PRIORITY(k->flags));
                kui_segmented(ui, .key = kui_key("priority"), .name = "Priority") {
                    for (int c = 0; c < WIFI_PRIORITY_CHOICES; c++)
                        kui_segment(ui, priority_names[c], KUI_KEY_N("seg", (uint64_t)c),
                                    .checked = c == chosen, .msg = PMC(ID_PRIORITY, i * 4 + c));
                }
                kui_box(ui, .width = KUI_GROW);
                kui_text(ui, "Join automatically", .color = KUI_TOKEN(KUI_C_TEXT_2));
                kui_switch(ui, "", .key = kui_key("auto"), .name = "Join automatically",
                           .checked = automatic, .msg = PMC(ID_AUTO, i));
            }
        }
    }
    part_close(ui);
    part_note(ui, "Of the saved networks in range, Kovalen joins the one with the highest "
                  "priority by itself (the strongest signal among equals): at start-up, and "
                  "when the connection is lost. Join automatically off: only when you click "
                  "Connect. A password is kept only as the network key, in a file only root "
                  "can read; Forget deletes it.");
}

static void view_sheet(kui_ui *ui)
{
    if (!sheet.open)
        return;
    bool secure = sheet.security != NET_WIFI_SEC_OPEN;
    char shown[GFX_TEXT_SAFE_SIZE(sizeof sheet.ssid)];
    char title[sizeof shown + 16];      /* never cut inside a character */
    if (sheet.hidden) {
        strlcpy(title, "Join Another Network", sizeof title);
    } else {
        gfx_text_safe(sheet.ssid, sizeof sheet.ssid, shown, sizeof shown);
        snprintf(title, sizeof title, "Connect to %s", shown);
    }
    kui_dialog_open(ui, KUI_P(.flags = PAGE_DIALOG_FLAGS, .key = kui_key("connect"), .msg = PM(ID_SHEET_CANCEL),
                              .width = KUI_FIXED(420), .gap = 10), title);
    if (sheet.hidden) {
        kui_text(ui, "Network name", .key = kui_key("name-label"),
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_field(ui, sheet.name_text, .key = kui_key("name"), .name = "Network name",
                  .placeholder = "As the router calls it", .msg = PM(ID_SHEET_NAME),
                  .max_length = NET_WIFI_SSID_MAX, .width = KUI_GROW);
        static const char *const kinds[] = { "Open", "WPA2-Personal" };
        kui_row(ui, .key = kui_key("security"), .width = KUI_GROW, .align_y = KUI_CENTER) {
            kui_text(ui, "Security", .width = KUI_GROW, .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_segmented(ui, .key = kui_key("kind"), .name = "Security") {
                for (int c = 0; c < 2; c++)
                    kui_segment(ui, kinds[c], KUI_KEY_N("seg", (uint64_t)c),
                                .checked = (c == 1) == secure,
                                .msg = PMC(ID_SHEET_SECURITY, c));
            }
        }
    }
    if (secure) {
        kui_text(ui, "Password", .key = kui_key("password-label"),
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
        /* The system's password box: dots, a hold-to-show eye, never in
         * the meaning tree, wiped after each frame; agents can't type in
         * it (KUI_PASSWORD). */
        kui_password(ui, sheet.password_text, .key = kui_key("password"), .name = "Password",
                     .placeholder = "8 to 63 characters", .msg = PM(ID_SHEET_PASSWORD),
                     .max_length = sizeof sheet.password_text - 1, .width = KUI_GROW);
    } else {
        kui_text(ui, "An open network: what this computer sends over it can be read by "
                     "anyone nearby.", .key = kui_key("open-note"), .flags = KUI_WRAP,
                 .width = KUI_GROW, .color = KUI_TOKEN(KUI_C_WARNING));
    }
    kui_row(ui, .key = kui_key("remember"), .width = KUI_GROW, .align_y = KUI_CENTER) {
        kui_text(ui, "Remember this network", .width = KUI_GROW);
        kui_switch(ui, "", .key = kui_key("switch"), .name = "Remember this network",
                   .checked = sheet.remember, .msg = PM(ID_SHEET_REMEMBER));
    }
    if (sheet.error[0])
        part_status(ui, sheet.error, DOT_DANGER);
    kui_text(ui, secure ? "The password is turned into the network key at once and only the "
                          "key is kept; remembered, in a file only root can read."
                        : "Remembered networks are joined by themselves when in range.",
             .key = kui_key("note"), .flags = KUI_WRAP, .width = KUI_GROW,
             .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
    kui_row(ui, .key = kui_key("buttons"), .width = KUI_GROW, .gap = 8, .align_x = KUI_END) {
        kui_button(ui, "Cancel", .key = kui_key("cancel"), .msg = PM(ID_SHEET_CANCEL));
        kui_button(ui, "Connect", .key = kui_key("ok"), .msg = PM(ID_SHEET_OK),
                   .variant = KUI_BUTTON_PRIMARY);
    }
    kui_close(ui);
}

static void view(kui_ui *ui)
{
    if (!have_device) {
        view_missing(ui);
        return;
    }
    char title[sizeof wifi_shown], line[sizeof message_shown + 32];
    enum part_dot dot = DOT_GREY;
    if (wifi.state == NET_WIFI_CONNECTED) {
        snprintf(title, sizeof title, "%s", wifi_shown);
        char address[24];
        format_ipv4(have_adapter && (adapter.flags & NET_ADAPTER_IPV4) ? adapter.ipv4 : 0,
                    address, sizeof address);
        snprintf(line, sizeof line, "Connected, %s, %s", wifi_security_text(wifi.security),
                 (wifi.flags & NET_WIFI_FLAG_ONLINE) ? address : "getting an address...");
        dot = (wifi.flags & NET_WIFI_FLAG_ONLINE) ? DOT_GOOD : DOT_WARNING;
    } else if (wifi.state >= NET_WIFI_CONNECTING) {
        snprintf(title, sizeof title, "%s", wifi_shown);
        snprintf(line, sizeof line, "%s...", wifi.state == NET_WIFI_HANDSHAKE
                                                 ? "Checking the password" : "Connecting");
        dot = DOT_WARNING;
    } else {
        strlcpy(title, wifi.state == NET_WIFI_OFF ? "Wi-Fi is off" : "Not connected",
                sizeof title);
        if (wifi.message[0] && ((wifi.flags & NET_WIFI_FLAG_FAILED) ||
                                wifi.state == NET_WIFI_UNAVAILABLE))
            snprintf(line, sizeof line, "%s", message_shown);
        else
            snprintf(line, sizeof line, "%s", wifi.device);
        if (wifi.state == NET_WIFI_UNAVAILABLE)
            dot = DOT_DANGER;
    }
    part_hero(ui, ICON_WIFI, title, line, dot);

    /* The radio. */
    char detail[sizeof wifi_shown + 64];   /* never cut inside a character */
    if (wifi.flags & NET_WIFI_FLAG_RFKILL)
        strlcpy(detail, "Switched off by the computer's Wi-Fi key or airplane-mode switch",
                sizeof detail);
    else if (wifi.state == NET_WIFI_OFF)
        strlcpy(detail, "Off: the card sends nothing (wired networking still works)",
                sizeof detail);
    else if (wifi.state >= NET_WIFI_CONNECTING)
        snprintf(detail, sizeof detail, "%s %s", state_words(), wifi_shown);
    else
        snprintf(detail, sizeof detail, "%s, %s", state_words(), wifi.device);
    part_card_open(ui, "radio");
    part_switch(ui, "Wi-Fi", detail, ID_RADIO, wifi.state != NET_WIFI_OFF,
                wifi.state >= NET_WIFI_OFF);
    part_close(ui);
    if (wifi.flags & NET_WIFI_FLAG_FIRMWARE_MISSING)
        part_status(ui, "The Wi-Fi firmware is not on the boot medium. On the computer that "
                        "builds Kovalen, run tools/fetch_firmware.sh and build the ISO again.",
                    DOT_WARNING);

    if (wifi.state >= NET_WIFI_CONNECTING)
        view_current(ui);
    view_nearby(ui);
    view_known(ui);
    if (have_adapter)
        part_adapter(ui, &adapter);
    part_note(ui, "Kovalen joins open and WPA2-Personal networks (WPA3-only and enterprise "
                  "networks are listed, but can't be joined yet). In the Terminal, 'wifi' "
                  "does the same; 'wifi log' shows what the driver did.");
    view_sheet(ui);
}

/* ------------------------------------------------------------ the dialog -- */

static void close_sheet(void)
{
    wipe(sheet.password_text, sizeof sheet.password_text);
    wipe(sheet.name_text, sizeof sheet.name_text);
    sheet.open = false;
}

static void open_sheet(const struct net_wifi_bss *b)
{
    wipe(&sheet, sizeof sheet);
    sheet.open = true;
    if (b == NULL) {
        sheet.hidden = true;
        sheet.security = NET_WIFI_SEC_WPA2_PSK;
        sheet.remember = true;
    } else {
        size_t n = b->ssid_len <= NET_WIFI_SSID_MAX ? b->ssid_len : NET_WIFI_SSID_MAX;
        memcpy(sheet.ssid, b->ssid, n);
        sheet.ssid[n] = '\0';
        sheet.security = b->security;
        /* Remembering an open network means joining it by itself later:
         * not unless asked for. */
        sheet.remember = b->security != NET_WIFI_SEC_OPEN;
    }
}

static void submit_sheet(void)
{
    const char *ssid = sheet.hidden ? sheet.name_text : sheet.ssid;
    size_t ssid_len = strlen(ssid);
    if (ssid_len == 0 || ssid_len > NET_WIFI_SSID_MAX) {
        strlcpy(sheet.error, "A network name has 1 to 32 characters.", sizeof sheet.error);
        return;
    }
    bool secure = sheet.security != NET_WIFI_SEC_OPEN;
    if (secure) {
        const char *problem = wifi_passphrase_problem(sheet.password_text,
                                                      strlen(sheet.password_text));
        if (problem != NULL) {
            strlcpy(sheet.error, problem, sizeof sheet.error);
            return;
        }
    }
    connect_later(ssid, ssid_len, secure ? sheet.password_text : NULL, sheet.remember);
    close_sheet();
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
        app_toast(true, "%s uses %s.", nearby_shown[i], wifi_security_text(b->security));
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

static void update(int id, int value, const struct kui_msg *m)
{
    int err = 0;
    switch (id) {
    case ID_PRIORITY: {
        int i = value / 4, c = value % 4;
        if (i < known_count && c < WIFI_PRIORITY_CHOICES)
            set_known(i, (known[i].flags & ~NET_WIFI_KNOWN_PRIORITY_MASK) |
                             wifi_priority_values[c] << NET_WIFI_KNOWN_PRIORITY_SHIFT);
        return;
    }
    case ID_AUTO:
        if (value >= 0 && value < known_count &&
            (m->value != 0) != !(known[value].flags & NET_WIFI_KNOWN_NO_AUTO))
            set_known(value, known[value].flags ^ NET_WIFI_KNOWN_NO_AUTO);
        return;
    case ID_RADIO:
        if ((m->value != 0) == (wifi.state != NET_WIFI_OFF))
            break;
        err = wifi_enable(m->value != 0);
        if (err < 0)
            say_error(err, "switch Wi-Fi");
        else if (m->value != 0) {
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
    case ID_SHEET_NAME:
    case ID_SHEET_PASSWORD:
        if (!sheet.open)
            return;
        part_text(m, id == ID_SHEET_NAME ? sheet.name_text : sheet.password_text,
                  id == ID_SHEET_NAME ? sizeof sheet.name_text : sizeof sheet.password_text);
        sheet.error[0] = '\0';
        if (m->value == KUI_EDIT_SUBMIT)
            submit_sheet();
        return;
    case ID_SHEET_REMEMBER:
        sheet.remember = m->value != 0;
        return;
    case ID_SHEET_SECURITY:
        sheet.security = value == 1 ? NET_WIFI_SEC_WPA2_PSK : NET_WIFI_SEC_OPEN;
        sheet.remember = value == 1;
        return;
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
}

static void leave(void)
{
    close_sheet();                      /* a typed password goes with the page */
}

const struct page page_wifi = {
    .name = "Wi-Fi",
    .key = "network/wifi",
    .aliases = "wifi|wlan|wireless",
    .keywords = "Wi-Fi|Wireless=Wi-Fi|WLAN=Wi-Fi|Airplane mode=Wi-Fi|Radio=Wi-Fi|"
                "Networks nearby|Scan|SSID=Networks nearby|Connect=Networks nearby|"
                "Password=Networks nearby|WPA2=Networks nearby|"
                "Current network|Disconnect=Current network|Access point=Current network|"
                "Other Network=Scan|Hidden network=Scan|Known networks|"
                "Saved networks=Known networks|Forget=Known networks|Priority=Known networks|"
                "Join automatically=Known networks|Auto-join=Known networks|"
                "Auto-connect=Known networks",
    .icon = ICON_WIFI,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .work = work,
    .leave = leave,    .person_only = true,
};
