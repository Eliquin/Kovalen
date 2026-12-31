/*
 * wifi.c - the station: scanning, connecting, the WPA2 handshake, and
 * 802.11 <-> Ethernet for the network stack. See wifi.h for the design.
 *
 * THE CONNECTION, step by step (the `state` below):
 *
 *   IDLE        ready, not connected
 *   SEARCH      the network asked for wasn't in the scan list: scanning
 *               for it by name (it may be hidden)
 *   AUTH        sent an Authentication frame (Open System: a formality
 *               that WPA2 keeps), waiting for the AP's answer
 *   ASSOC       sent an Association Request (our capabilities, rates and
 *               security choice), waiting for the response and our
 *               association id
 *   HANDSHAKE   WPA2: the 4-way handshake proves both sides know the
 *               password and makes the keys. netk, the network service,
 *               does it (docs/SERVICES.md section 12): the station hands
 *               it the EAPOL frames and the PMK, sends what it answers,
 *               and installs the keys it makes
 *   CONNECTED   data flows; the netdev's link is up, so DHCP starts
 *
 * Every step has a deadline and a few retries; whatever fails, the
 * station goes back to IDLE, tells the AP it left (Deauthentication),
 * undoes the driver's state, and says why in the status (`message`),
 * which the network flyout shows. A connection that was up and is lost -
 * the AP went away, or sent us away - is retried by itself, with growing
 * pauses, until the person disconnects.
 *
 * DATA, once connected:
 *   to the AP     Ethernet [dst][src][type][payload] becomes
 *                 802.11 data, to-DS: A1 = BSSID, A2 = us, A3 = dst,
 *                 body = LLC/SNAP AA AA 03 00 00 00 [type] [payload],
 *                 encrypted with CCMP (the TK) on a WPA2 network
 *   from the AP   from-DS: A1 = us (or a group address), A2 = BSSID,
 *                 A3 = the source; decrypted (TK for us, the GTK for
 *                 group frames), the packet number checked against
 *                 replays, and turned back into Ethernet
 * EAPOL frames (EtherType 0x888E) go to netk, never to the stack; the
 * kernel doesn't read them.
 */
#include <stdarg.h>
#include "net/wifi/wifi.h"
#include "drivers/driver_list.h"
#include "net/wifi/wifi_log.h"
#include "net/wifi/ieee80211.h"
#include "net/service.h"
#include "net/wifi/wpa_crypto.h"
#include "net/net.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sync/spinlock.h"
#include "sync/mutex.h"
#include "lib/aes.h"
#include "lib/aes_xts.h"               /* aes_hardware */
#include "lib/format.h"
#include "lib/random.h"
#include "lib/sha256.h"                 /* secure_zero, constant_time_equal */
#include "lib/string.h"
#include "lib/errno.h"
#include "boot/boot_info.h"             /* boot_cmdline_has */

#define RX_SLOTS            64          /* frames from the driver        */
#define RX_MGMT_RESERVE     8           /* ... the last ones not for data */
#define ROUND_SLOW_MS       50          /* a round this long is logged    */
#define FRAMES_PER_ROUND    16          /* each way, then the card again  */
#define RX_SLOT_SIZE        WLAN_FRAME_MAX
#define ETH_SLOTS           32          /* Ethernet frames each way      */

#define AUTH_TIMEOUT_MS     400
#define ASSOC_TIMEOUT_MS    600
#define MGMT_TRIES          4
#define HANDSHAKE_MS        6000        /* from association to message 3 */
#define SCAN_TIMEOUT_MS     20000
#define BSS_FRESH_MS        30000       /* a scan entry good enough to join */
#define BSS_EXPIRE_MS       120000      /* older entries leave the list  */
#define BEACON_LOSS_MS      10000
#define AUTO_SCAN_MS        60000       /* look for saved networks       */
/* K1065: a handshake that failed after netk answered message 1 is no
 * proof of a wrong password - a forged deauthentication or an impostor
 * AP with the network's name ends one just the same. "Wrong password"
 * only after PASSWORD_STRIKES such failures in a row (each the AP's
 * silence, or its deauthentication with a reason that means the
 * handshake failed) - on the network, for a first attempt; on one access
 * point, once a connection worked (handshake_failed says why). An AP
 * whose handshake failed is passed over for SKIP_BSS_MS when another of
 * the network's is in range. */
#define PASSWORD_STRIKES    2
#define SKIP_BSS_MS         60000
/* A connection that worked and was lost (owner, 30 December 2026): try
 * again RECONNECT_TRIES times - the first after RECONNECT_FIRST_MS (a
 * moment's loss: a kick, a few missed beacons), the rest RECONNECT_PAUSE_MS
 * apart - then give up as if the person had pressed Disconnect, so a
 * network that is gone or whose password was changed costs no more radio
 * time, battery or log lines. A network down for a while (a router
 * restarting) is back within the 5 tries' 12 minutes. */
#define RECONNECT_TRIES     5
#define RECONNECT_FIRST_MS  1000
#define RECONNECT_PAUSE_MS  180000
#define STORE_RETRY_MS      5000
#define POLL_BUSY_MS        2           /* while connecting / traffic    */
#define POLL_CONNECTED_MS   5
#define POLL_IDLE_MS        50
/* With a driver whose interrupts kick the thread (hw->interrupts), the
 * rounds come when something happened; the timed ones are only a safety
 * net, and the protocol's own timers (400 ms and more) need no more than
 * POLL_IRQ_BUSY_MS (K381: 200-500 wake-ups a second, polled, while
 * connected; about 10 plus the card's interrupts with them). */
#define POLL_IRQ_BUSY_MS    20
#define POLL_IRQ_SAFETY_MS  100
#define WAKEUPS_LOG_MS      60000       /* "wake-ups a second" in the log */
#define LINK_MBPS           54          /* legacy OFDM rates only        */

enum sta_state { ST_IDLE, ST_SEARCH, ST_AUTH, ST_ASSOC, ST_HANDSHAKE, ST_CONNECTED };
static const char *const state_names[] = { "idle", "searching", "authenticating",
                                           "associating", "handshake", "connected" };

/* Requests from other threads (bits of `requests`). */
#define REQ_START       (1u << 0)
#define REQ_SCAN        (1u << 1)
#define REQ_CONNECT     (1u << 2)
#define REQ_DISCONNECT  (1u << 3)
#define REQ_RADIO_OFF   (1u << 4)
#define REQ_RADIO_ON    (1u << 5)
#define REQ_STORE       (1u << 6)
#define REQ_DETACH      (1u << 7)
#define REQ_SERVICE     (1u << 8)       /* netk queued something           */
#define REQ_TEST_PN     (1u << 9)       /* tests: wifi_test_set_tx_pn       */
#define REQ_POWER_SAVE  (1u << 10)      /* the power-saving setting changed */

/* What netk asked the station to do (net/service.h), queued for the
 * station's thread: an EAPOL frame to send, keys to install, a handshake
 * that failed. Each names its handshake; one for an older handshake is
 * dropped. */
enum service_kind { SVC_EAPOL = 1, SVC_KEYS, SVC_FAILED };
struct service_command {
    enum service_kind kind;
    uint32_t handshake;
    /* The service's generation when netk sent it (net_service_generation,
     * read on netk's own thread): which netk answered. Read later, on the
     * station's thread, a netk killed in between would already count as
     * the next one - and its silence would read as a wrong password. */
    uint32_t generation;
    size_t   length;                    /* SVC_EAPOL                       */
    uint8_t  frame[NET_SVC_EAPOL_MAX];
    struct net_svc_keys keys;           /* SVC_KEYS                        */
    uint32_t reason;                    /* SVC_FAILED                      */
    char     message[NET_SVC_MESSAGE_MAX];
};
#define SERVICE_SLOTS   4

struct saved_network {
    uint8_t ssid[NET_WIFI_SSID_MAX];
    uint8_t ssid_len;
    bool    open;
    bool    no_auto;                    /* joined only when asked to       */
    uint8_t priority;                   /* 0-15: the highest in range wins */
    uint8_t pmk[WPA_PMK_LEN];
};

/* A queue of frames: fixed slots, copied in and out under the lock. */
struct ring {
    uint8_t  *memory;
    uint16_t *lengths;
    int8_t   *signals;
    uint8_t  *channels;
    size_t    slots, slot_size, head, count;
};

static struct {
    /* --- under `lock` --- */
    struct spinlock lock;
    struct wait_queue wake;
    bool kicked;
    unsigned requests;
    struct wifi_hw *hw, *hw_detaching;
    struct {
        uint8_t ssid[NET_WIFI_SSID_MAX];
        size_t  ssid_len;
        uint8_t pmk[WPA_PMK_LEN];
        bool    has_pmk, save;
    } req;
    struct net_wifi_status status;
    struct wifi_bss bss[NET_WIFI_RESULTS_MAX];
    size_t bss_count;
    struct saved_network saved[NET_WIFI_KNOWN_MAX];
    size_t saved_count;
    bool saved_loaded, saved_dirty;
    /* The radio switch, kept in the same file (K151): off stays off from
     * one start to the next. `radio_chosen`: switched since the file was
     * last read, so what the file says when it is read doesn't win. */
    bool radio_off_saved, radio_chosen;
    /* The network-off switch (net/netaccess.c, P5): the radio is held off
     * whatever the saved switch says, which stays as it was. */
    bool held_off;
    /* Power saving while connected (K399), kept in the same file as a
     * line "powersave off"; `ps_chosen` as `radio_chosen`. */
    bool ps_off_saved, ps_chosen;
    struct ring rx, to_air, to_stack;
    bool link_wanted;
    uint64_t rx_dropped;
    /* The thread's rounds (poll, frames each way, timers): the longest
     * since asked (tests), and when one was last said to be slow. */
    uint64_t round_max_ns, round_slow_logged_ms;
    /* The current round's time in CCMP (the wifi thread's own): a slow
     * round says how much of it was the cryptography (K354). */
    uint64_t round_crypto_ns;
    /* Wake-ups of the thread (each round), said in the log once a minute
     * while a device is there: what the thread costs the battery. */
    uint64_t wakeups, wakeups_since_ms;
    /* netk's commands, and the handshake they may be for (the thread's
     * `handshake`, copied here so a command can be refused at once). */
    struct service_command service[SERVICE_SLOTS];
    size_t service_head, service_count;
    uint32_t handshake_current;
    uint64_t test_tx_pn;                /* REQ_TEST_PN's value              */
    /* Tests (K354): the last rounds that handled frames, oldest first
     * from round_head; wifi_test_rounds reads them. */
    struct wifi_test_round rounds[WIFI_TEST_ROUNDS];
    size_t round_head, round_count;

    /* --- set once --- */
    bool created;
    struct netdev dev;

    /* --- the wifi thread's own --- */
    enum sta_state state;
    bool device_ok, radio_on, scanning, scan_for_search, scan_for_auto;
    uint64_t scan_deadline;
    struct wifi_bss ap;
    uint8_t target_ssid[NET_WIFI_SSID_MAX];
    size_t target_ssid_len;
    uint8_t pmk[WPA_PMK_LEN];
    bool has_pmk, save_on_success, want_connected, was_connected;
    /* "Disconnect" was asked for: no joining by itself until a connect is
     * asked for again or the radio comes back on (NET_WIFI_DISCONNECT). */
    bool auto_paused;
    unsigned reconnects;
    uint64_t reconnect_at, next_auto_scan, next_store_try;
    uint64_t deadline;
    unsigned tries;
    uint16_t aid, sequence;
    uint64_t last_beacon_ms, last_traffic_ms;
    /* K1071: beacons naming our AP that did not match it (handle_mgmt). */
    uint64_t forged_beacons;
    /* WPA2. The handshake itself is netk's: `handshake` is its number
     * (net/service.c), 0 when there is none; msg2_sent says netk answered
     * a message 1 (so a handshake that then stops means a wrong
     * password - if the same netk was there all along: msg2_generation,
     * net_service_generation()). The keys are the kernel's: netk
     * installs them, and the kernel still refuses a key reinstallation
     * (KRACK) and a replay counter that doesn't move on. */
    bool secure, msg2_sent, ptk_installed, gtk_installed;
    /* K1065: handshake failures in a row - on the network for a first
     * attempt, on strike_bssid once a connection worked (cleared by a
     * connection, a new connect request, or then another AP) - and the AP to
     * pass over until skip_until (bss_best). The thread's own; bss_best
     * reads skip_* under sta.lock, which every write takes too. */
    uint8_t strike_bssid[6], skip_bssid[6];
    unsigned strikes;
    uint64_t skip_until;
    uint32_t handshake, msg2_generation;
    uint8_t own_rsn_ie[24];
    size_t own_rsn_ie_len;
    struct wpa_ptk ptk;                 /* the TK encrypts; the KCK and KEK
                                         * are kept for a restarted netk */
    uint8_t gtk[NET_SVC_GTK_MAX];
    size_t gtk_len;
    unsigned gtk_id;
    uint64_t replay, tx_pn;             /* replay: netk's, for a restart  */
    /* The pairwise key's packet numbers are (nearly) used up: the thread
     * connects again for new keys (renew_keys) before it waits again. */
    bool renew_keys;
    uint64_t rx_pn[17];                 /* per TID; [16] = non-QoS       */
    uint64_t rx_pn_group[4];
    /* status the thread publishes */
    uint32_t fail_reason;
    char message[80];
    bool failed;
    char device_message[80];
    bool device_problem, firmware_missing, starting;
    bool driver_failed;             /* told the driver list (driver_list.h) */
    /* K1194, the hardware radio switch (RF-kill). `rfkill`: seen off, the
     * device stopped (or never started) for it - written by the thread,
     * read by the system calls (atomic). `switch_seen`/`switch_off`: what
     * the driver said last from inside an op (wifi_hw_radio_switch),
     * acted on after it (handle_radio_switch); `switch_was_off`: it said
     * off at least once since - an off and on again in between still
     * stops and starts the device (the firmware lost its radio). */
    bool rfkill, switch_seen, switch_off, switch_was_off;
    uint64_t next_switch_look;
    /* The switch came on with the device never started and the radio not
     * wanted (left off, or the network held off): it is started only when
     * the radio is switched on (the fresh review of K1194, F7). Written by
     * the thread, read by the system calls (atomic). */
    bool start_deferred;
    bool ps_active;                 /* the driver dozes (ops->power_save on) */
} sta = {
    .lock = SPINLOCK_INIT("wifi"),
    .wake = WAIT_QUEUE_INIT(sta.wake, "wifi"),
};

static char store_path[FILE_PATH_MAX] = WIFI_STORE_PATH;

/* ------------------------------------------------------------- helpers -- */

static void request(unsigned what)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    sta.requests |= what;
    sta.kicked = true;
    wait_queue_wake_all(&sta.wake);
    spin_unlock_irqrestore(&sta.lock, flags);
}

static bool ring_init(struct ring *r, size_t slots, size_t slot_size)
{
    r->memory = kmalloc(slots * slot_size);
    r->lengths = kcalloc(slots, sizeof *r->lengths);
    r->signals = kcalloc(slots, 1);
    r->channels = kcalloc(slots, 1);
    r->slots = slots;
    r->slot_size = slot_size;
    r->head = r->count = 0;
    return r->memory && r->lengths && r->signals && r->channels;
}

/* Lock held. False if full or too big. */
static bool ring_put(struct ring *r, const uint8_t *data, size_t length, int signal,
                     unsigned channel)
{
    if (r->count == r->slots || length > r->slot_size || length == 0)
        return false;
    size_t slot = (r->head + r->count) % r->slots;
    memcpy(r->memory + slot * r->slot_size, data, length);
    r->lengths[slot] = (uint16_t)length;
    r->signals[slot] = (int8_t)signal;
    r->channels[slot] = (uint8_t)channel;
    r->count++;
    return true;
}

/* Lock held. The length, or 0 if empty. */
static size_t ring_get(struct ring *r, uint8_t *out, int *signal, unsigned *channel)
{
    if (r->count == 0)
        return 0;
    size_t slot = r->head;
    size_t length = r->lengths[slot];
    memcpy(out, r->memory + slot * r->slot_size, length);
    if (signal)
        *signal = r->signals[slot];
    if (channel)
        *channel = r->channels[slot];
    r->head = (r->head + 1) % r->slots;
    r->count--;
    return length;
}

static void ring_clear(struct ring *r)
{
    r->head = r->count = 0;
}

static void ssid_text(const uint8_t *ssid, size_t length, char *out, size_t size)
{
    /* SSIDs are bytes: show the printable ones, '?' for the rest. */
    size_t n = 0;
    for (size_t i = 0; i < length && n + 1 < size; i++)
        out[n++] = ssid[i] >= 32 && ssid[i] < 127 ? (char)ssid[i] : '?';
    out[n] = '\0';
}

#define MAC_FMT "%02x:%02x:%02x:%02x:%02x:%02x"
#define MAC_ARGS(m) (m)[0], (m)[1], (m)[2], (m)[3], (m)[4], (m)[5]

static const char *target_name(void)
{
    static char name[NET_WIFI_SSID_MAX + 1];
    ssid_text(sta.target_ssid, sta.target_ssid_len, name, sizeof name);
    return name;
}

/* --------------------------------------------------------------- status -- */

/* The boot option wifips=off: no power saving at all this boot, whatever
 * the file or a later NET_WIFI_POWER_SAVE says - the way out when a
 * card or an AP misbehaves while the radio dozes. Read once. */
static bool power_save_boot_off(void)
{
    static int off = -1;                /* (two threads may both look: same answer) */
    int v = __atomic_load_n(&off, __ATOMIC_RELAXED);
    if (v < 0) {
        v = boot_cmdline_has("wifips=off") ? 1 : 0;
        __atomic_store_n(&off, v, __ATOMIC_RELAXED);
    }
    return v == 1;
}

/* Build the status the system call shows from the thread's state. */
static void publish(void)
{
    struct net_wifi_status s;
    memset(&s, 0, sizeof s);
    struct wifi_hw *hw = sta.hw;
    s.adapter = sta.created ? sta.dev.index : NET_NONE;
    if (hw == NULL) {
        s.state = NET_WIFI_NO_DEVICE;
        strlcpy(s.message, "No Wi-Fi adapter", sizeof s.message);
    } else if (sta.rfkill) {
        /* K1194: off by the switch, whatever the saved switch says. */
        s.state = NET_WIFI_OFF;
        s.flags |= NET_WIFI_FLAG_RFKILL;
        strlcpy(s.message, "The radio is switched off (the Wi-Fi key or switch)",
                sizeof s.message);
    } else if (sta.device_problem) {
        s.state = NET_WIFI_UNAVAILABLE;
        strlcpy(s.message, sta.device_message, sizeof s.message);
    } else if (sta.start_deferred && !sta.device_ok) {
        s.state = NET_WIFI_OFF;         /* F7: off, as chosen; not started */
        strlcpy(s.message, "Wi-Fi is off", sizeof s.message);
    } else if (sta.starting || !sta.device_ok) {
        s.state = NET_WIFI_STARTING;
        strlcpy(s.message, sta.device_message[0] ? sta.device_message : "Starting",
                sizeof s.message);
    } else if (!sta.radio_on) {
        s.state = NET_WIFI_OFF;
        strlcpy(s.message, "Wi-Fi is off", sizeof s.message);
    } else {
        static const uint32_t map[] = { NET_WIFI_DISCONNECTED, NET_WIFI_CONNECTING,
                                        NET_WIFI_CONNECTING, NET_WIFI_CONNECTING,
                                        NET_WIFI_HANDSHAKE, NET_WIFI_CONNECTED };
        s.state = map[sta.state];
        const char *name = target_name();
        switch (sta.state) {
        case ST_IDLE:
            if (sta.failed)
                strlcpy(s.message, sta.message, sizeof s.message);
            else if (sta.want_connected)
                ksnprintf(s.message, sizeof s.message, "Waiting to reconnect to %s", name);
            else
                strlcpy(s.message, "Not connected", sizeof s.message);
            break;
        case ST_SEARCH:
            ksnprintf(s.message, sizeof s.message, "Looking for %s", name);
            break;
        case ST_AUTH:
        case ST_ASSOC:
            ksnprintf(s.message, sizeof s.message, "Connecting to %s", name);
            break;
        case ST_HANDSHAKE:
            ksnprintf(s.message, sizeof s.message, "Checking the password for %s", name);
            break;
        case ST_CONNECTED:
            ksnprintf(s.message, sizeof s.message, "Connected to %s", name);
            break;
        }
        if (sta.state != ST_IDLE || sta.want_connected) {
            memcpy(s.ssid, sta.target_ssid, sta.target_ssid_len);
            s.ssid_len = (uint8_t)sta.target_ssid_len;
        }
        if (sta.state >= ST_AUTH) {
            memcpy(s.bssid, sta.ap.bssid, 6);
            s.channel = sta.ap.channel;
            s.security = sta.ap.security;
            s.signal_dbm = sta.ap.signal_dbm;
            s.quality = (uint8_t)wifi_signal_quality(sta.ap.signal_dbm);
        }
    }
    if (sta.scanning)
        s.flags |= NET_WIFI_FLAG_SCANNING;
    if (sta.failed && sta.state == ST_IDLE)
        s.flags |= NET_WIFI_FLAG_FAILED;
    if (sta.firmware_missing)
        s.flags |= NET_WIFI_FLAG_FIRMWARE_MISSING;
    if (sta.ps_active)
        s.flags |= NET_WIFI_FLAG_POWER_SAVE;
    s.reason = sta.fail_reason;
    if (hw != NULL)
        strlcpy(s.device, hw->name, sizeof s.device);

    bool ps_boot_off = power_save_boot_off();
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    for (size_t i = 0; i < sta.saved_count; i++)
        if (sta.saved[i].ssid_len == s.ssid_len && s.ssid_len > 0 &&
            memcmp(sta.saved[i].ssid, s.ssid, s.ssid_len) == 0)
            s.flags |= NET_WIFI_FLAG_SAVED;
    if (sta.ps_off_saved || ps_boot_off)
        s.flags |= NET_WIFI_FLAG_POWER_SAVE_OFF;
    s.generation = sta.status.generation;
    if (memcmp(&s, &sta.status, sizeof s) != 0) {
        s.generation++;
        sta.status = s;
    }
    spin_unlock_irqrestore(&sta.lock, flags);
    netdev_changed();
}

static void set_link(bool up)
{
    __atomic_store_n(&sta.link_wanted, up, __ATOMIC_RELEASE);
    netdev_kick();
}

/* ------------------------------------------------------------ the store -- */

/*
 * Saved networks: one line each, in root's settings folder,
 *   psk <ssid in hex> <PMK in hex>
 *   open <ssid in hex>
 * and the radio switch, a system-wide setting (K151): a line
 *   radio off
 * when it was left off (none: on). Kernels before it skip that line.
 * The PMK is what the passphrase turns into (PBKDF2): enough to connect,
 * but not the passphrase itself. The file is root's alone (mode 0600, in
 * a folder only root can see). All file work happens on the wifi thread,
 * as root.
 */
static int hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

static size_t read_hex(const char *text, uint8_t *out, size_t max, const char **end)
{
    size_t n = 0;
    while (n < max) {
        int hi = hex_digit(text[0]);
        if (hi < 0)
            break;
        int lo = hex_digit(text[1]);
        if (lo < 0)
            break;
        out[n++] = (uint8_t)(hi << 4 | lo);
        text += 2;
    }
    *end = text;
    return n;
}

static void write_hex(char *out, const uint8_t *data, size_t length)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < length; i++) {
        out[2 * i] = digits[data[i] >> 4];
        out[2 * i + 1] = digits[data[i] & 15];
    }
    out[2 * length] = '\0';
}

static struct cred become_root(bool *switched)
{
    *switched = cred_can_switch();
    return *switched ? cred_set_current(CRED_ROOT) : CRED_ROOT;
}

/* The folder the file lives in exists (else /home isn't ready yet). */
static bool store_folder_exists(void)
{
    char folder[FILE_PATH_MAX];
    strlcpy(folder, store_path, sizeof folder);
    char *slash = strrchr(folder, '/');
    if (slash == NULL || slash == folder)
        return true;
    *slash = '\0';
    struct file_info info;
    if (vfs_stat(folder, &info) == 0)
        return true;
    /* Root's Settings folder may not exist yet: its parent will do. */
    slash = strrchr(folder, '/');
    if (slash == NULL || slash == folder)
        return false;
    *slash = '\0';
    if (vfs_stat(folder, &info) != 0)
        return false;
    *slash = '/';
    return vfs_mkdir(folder) == 0;
}

static void store_load(void)
{
    bool switched;
    struct cred old = become_root(&switched);
    void *data = NULL;
    size_t size = 0;
    int err = -ENOENT;
    bool folder = store_folder_exists();
    if (folder)
        err = vfs_read_whole(store_path, 16 * 1024, &data, &size);
    if (switched)
        cred_set_current(old);
    if (!folder || (err < 0 && err != -ENOENT)) {
        if (data)
            kfree(data);
        return;                         /* try again later */
    }
    struct saved_network list[NET_WIFI_KNOWN_MAX];
    size_t count = 0;
    bool radio_off = false, ps_off = false;
    const char *p = data, *end = (const char *)data + size;
    while (p != NULL && p < end && count < NET_WIFI_KNOWN_MAX) {
        char line[256];
        size_t n = 0;
        while (p < end && *p != '\n' && n + 1 < sizeof line)
            line[n++] = *p++;
        while (p < end && *p != '\n')
            p++;
        p++;
        line[n] = '\0';
        struct saved_network s;
        memset(&s, 0, sizeof s);
        const char *q;
        if (strncmp(line, "psk ", 4) == 0) {
            s.ssid_len = (uint8_t)read_hex(line + 4, s.ssid, NET_WIFI_SSID_MAX, &q);
            if (*q != ' ' || read_hex(q + 1, s.pmk, WPA_PMK_LEN, &q) != WPA_PMK_LEN)
                continue;
        } else if (strncmp(line, "open ", 5) == 0) {
            s.ssid_len = (uint8_t)read_hex(line + 5, s.ssid, NET_WIFI_SSID_MAX, &q);
            s.open = true;
        } else {
            radio_off |= strcmp(line, "radio off") == 0;
            ps_off |= strcmp(line, "powersave off") == 0;
            continue;
        }
        /* The options after it (written since NET_WIFI_KNOWN_SET; older
         * files have none): " noauto", " prio=N". */
        s.priority = NET_WIFI_PRIORITY_DEFAULT;
        while (*q == ' ') {
            q++;
            if (strncmp(q, "noauto", 6) == 0 && (q[6] == ' ' || q[6] == '\0')) {
                s.no_auto = true;
            } else if (strncmp(q, "prio=", 5) == 0 && q[5] >= '0' && q[5] <= '9') {
                unsigned v = (unsigned)(q[5] - '0');
                if (q[6] >= '0' && q[6] <= '9')
                    v = v * 10 + (unsigned)(q[6] - '0');
                if (v <= NET_WIFI_PRIORITY_MAX)
                    s.priority = (uint8_t)v;
            }
            while (*q != ' ' && *q != '\0')
                q++;
        }
        if (s.ssid_len > 0)
            list[count++] = s;
        secure_zero(&s, sizeof s);
    }
    if (data) {
        secure_zero(data, size);
        kfree(data);
    }
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    if (!sta.saved_loaded) {
        /* Networks saved before the file could be read stay too. */
        for (size_t i = 0; i < count; i++) {
            bool have = false;
            for (size_t j = 0; j < sta.saved_count; j++)
                have |= sta.saved[j].ssid_len == list[i].ssid_len &&
                        memcmp(sta.saved[j].ssid, list[i].ssid, list[i].ssid_len) == 0;
            if (!have && sta.saved_count < NET_WIFI_KNOWN_MAX)
                sta.saved[sta.saved_count++] = list[i];
        }
        /* The switch as it was left, unless it was switched since. */
        if (!sta.radio_chosen)
            sta.radio_off_saved = radio_off;
        if (!sta.ps_chosen && sta.ps_off_saved != ps_off) {
            sta.ps_off_saved = ps_off;
            sta.requests |= REQ_POWER_SAVE;     /* (applied on this thread, next) */
        }
        sta.saved_loaded = true;
    }
    size_t total = sta.saved_count;
    bool off = sta.radio_off_saved;
    spin_unlock_irqrestore(&sta.lock, flags);
    secure_zero(list, sizeof list);
    wifi_log(KLOG_INFO, "%lu saved network(s)%s", (uint64_t)total,
             off ? "; the radio was left off" : "");
}

static void store_save(void)
{
    char *text = kmalloc(8 * 1024);
    if (text == NULL)
        return;
    size_t n = (size_t)ksnprintf(text, 8 * 1024,
                                 "# Kovalen saved Wi-Fi networks (root only). Per line:\n"
                                 "# psk <network name in hex> <WPA2 key in hex> | "
                                 "open <network name in hex>,\n"
                                 "# then perhaps: noauto (not joined by itself), "
                                 "prio=0..15 (default 8)\n"
                                 "# radio off: the Wi-Fi switch was left off\n"
                                 "# powersave off: no power saving while connected\n");
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    if (sta.radio_off_saved)
        n += (size_t)ksnprintf(text + n, 8 * 1024 - n, "radio off\n");
    if (sta.ps_off_saved)
        n += (size_t)ksnprintf(text + n, 8 * 1024 - n, "powersave off\n");
    for (size_t i = 0; i < sta.saved_count; i++) {
        char ssid[2 * NET_WIFI_SSID_MAX + 1], pmk[2 * WPA_PMK_LEN + 1];
        write_hex(ssid, sta.saved[i].ssid, sta.saved[i].ssid_len);
        if (sta.saved[i].open) {
            n += (size_t)ksnprintf(text + n, 8 * 1024 - n, "open %s", ssid);
        } else {
            write_hex(pmk, sta.saved[i].pmk, WPA_PMK_LEN);
            n += (size_t)ksnprintf(text + n, 8 * 1024 - n, "psk %s %s", ssid, pmk);
            secure_zero(pmk, sizeof pmk);
        }
        if (sta.saved[i].no_auto)
            n += (size_t)ksnprintf(text + n, 8 * 1024 - n, " noauto");
        if (sta.saved[i].priority != NET_WIFI_PRIORITY_DEFAULT)
            n += (size_t)ksnprintf(text + n, 8 * 1024 - n, " prio=%u",
                                   (unsigned)sta.saved[i].priority);
        n += (size_t)ksnprintf(text + n, 8 * 1024 - n, "\n");
    }
    sta.saved_dirty = false;
    spin_unlock_irqrestore(&sta.lock, flags);

    bool switched;
    struct cred old = become_root(&switched);
    int err = store_folder_exists() ? 0 : -ENOENT;
    struct vfs_file *file = NULL;
    if (err == 0)
        err = vfs_open(store_path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &file);
    if (err == 0) {
        long written = vfs_write(file, text, n);
        err = written < 0 ? (int)written : (size_t)written != n ? -ENOSPC : 0;
        vfs_close(file);
        vfs_chmod(store_path, FILE_MODE_OWNER_R | FILE_MODE_OWNER_W);
        vfs_sync_all();
    }
    if (switched)
        cred_set_current(old);
    secure_zero(text, 8 * 1024);
    kfree(text);
    if (err < 0) {
        flags = spin_lock_irqsave(&sta.lock);
        sta.saved_dirty = true;
        spin_unlock_irqrestore(&sta.lock, flags);
        wifi_log(KLOG_WARN, "can't save the networks to %s yet (%s); will retry", store_path,
                 error_name(err));
    } else {
        wifi_trace("saved networks written to %s", store_path);
    }
}

/* Lock held. The saved entry for an SSID, or NULL. */
static struct saved_network *saved_find(const uint8_t *ssid, size_t length)
{
    for (size_t i = 0; i < sta.saved_count; i++)
        if (sta.saved[i].ssid_len == length && memcmp(sta.saved[i].ssid, ssid, length) == 0)
            return &sta.saved[i];
    return NULL;
}

static void remember_network(void)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    struct saved_network *s = saved_find(sta.target_ssid, sta.target_ssid_len);
    bool no_auto = false;
    uint8_t priority = NET_WIFI_PRIORITY_DEFAULT;
    if (s != NULL) {
        no_auto = s->no_auto;           /* saved again: the choices stay */
        priority = s->priority;
    } else if (sta.saved_count < NET_WIFI_KNOWN_MAX) {
        s = &sta.saved[sta.saved_count++];
    }
    if (s != NULL) {
        memset(s, 0, sizeof *s);
        s->no_auto = no_auto;
        s->priority = priority;
        memcpy(s->ssid, sta.target_ssid, sta.target_ssid_len);
        s->ssid_len = (uint8_t)sta.target_ssid_len;
        s->open = !sta.secure;
        if (sta.secure)
            memcpy(s->pmk, sta.pmk, WPA_PMK_LEN);
        sta.saved_dirty = true;
    }
    spin_unlock_irqrestore(&sta.lock, flags);
    if (s != NULL)
        wifi_log(KLOG_INFO, "network %s saved (its key, not its passphrase)", target_name());
}

/* ------------------------------------------------------- the scan list -- */

static void bss_update(const struct wifi_bss *b)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    struct wifi_bss *slot = NULL;
    for (size_t i = 0; i < sta.bss_count; i++)
        if (memcmp(sta.bss[i].bssid, b->bssid, 6) == 0)
            slot = &sta.bss[i];
    bool fresh = slot == NULL;
    if (slot == NULL && sta.bss_count < NET_WIFI_RESULTS_MAX)
        slot = &sta.bss[sta.bss_count++];
    if (slot == NULL) {
        /* Full: replace the oldest, or the weakest if it is quieter -
         * never the AP we are joined to (K1071: a flood of beacons from
         * made-up BSSIDs, which anyone can send, would push it out, and
         * with it what a reconnect looks for). */
        bool joined = sta.state >= ST_AUTH;
        for (size_t i = 0; i < sta.bss_count; i++) {
            if (joined && memcmp(sta.bss[i].bssid, sta.ap.bssid, 6) == 0)
                continue;
            if (slot == NULL || sta.bss[i].seen_ms < slot->seen_ms ||
                (sta.bss[i].seen_ms == slot->seen_ms && sta.bss[i].signal_dbm < slot->signal_dbm))
                slot = &sta.bss[i];
        }
        if (slot != NULL && slot->signal_dbm > b->signal_dbm &&
            timer_uptime_ms() - slot->seen_ms < BSS_FRESH_MS)
            slot = NULL;
    }
    if (slot != NULL) {
        uint8_t ssid[NET_WIFI_SSID_MAX];
        uint8_t ssid_len = slot->ssid_len;
        memcpy(ssid, slot->ssid, sizeof ssid);
        *slot = *b;
        slot->seen_ms = timer_uptime_ms();
        if (b->ssid_len == 0 && !fresh) {
            /* A hidden network's beacon: keep the name a probe response told. */
            memcpy(slot->ssid, ssid, sizeof ssid);
            slot->ssid_len = ssid_len;
        }
    }
    spin_unlock_irqrestore(&sta.lock, flags);
    if (fresh && slot != NULL) {
        char name[NET_WIFI_SSID_MAX + 1];
        ssid_text(b->ssid, b->ssid_len, name, sizeof name);
        wifi_trace("bss " MAC_FMT " \"%s\" ch %u %d dBm %s%s", MAC_ARGS(b->bssid),
                   b->ssid_len ? name : "(hidden)", b->channel, b->signal_dbm,
                   wifi_security_name(b->security), b->supported ? "" : " (unsupported)");
    }
}

static void bss_expire(void)
{
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    for (size_t i = 0; i < sta.bss_count;) {
        if (now - sta.bss[i].seen_ms > BSS_EXPIRE_MS)
            sta.bss[i] = sta.bss[--sta.bss_count];
        else
            i++;
    }
    spin_unlock_irqrestore(&sta.lock, flags);
}

/* The strongest recently heard AP of this network, preferring ones we
 * can connect to. False if none. `secure_only`: we know the network has
 * a password, so an OPEN access point with its name is not it - it is
 * someone else's, perhaps an "evil twin" set up to catch our traffic. */
static bool bss_best(const uint8_t *ssid, size_t length, bool secure_only, struct wifi_bss *out)
{
    uint64_t now = timer_uptime_ms();
    bool found = false;
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    for (size_t i = 0; i < sta.bss_count; i++) {
        const struct wifi_bss *b = &sta.bss[i];
        if (b->ssid_len != length || memcmp(b->ssid, ssid, length) != 0 ||
            now - b->seen_ms > BSS_FRESH_MS)
            continue;
        if (secure_only && b->security == NET_WIFI_SEC_OPEN)
            continue;
        /* K1065: an AP whose handshake just failed comes after the rest
         * (an impostor with the name and a stronger signal would else be
         * chosen again and again); alone, it is still tried. */
        bool skipped = now < sta.skip_until && memcmp(b->bssid, sta.skip_bssid, 6) == 0;
        bool best_skipped = found && now < sta.skip_until &&
                            memcmp(out->bssid, sta.skip_bssid, 6) == 0;
        if (!found || (b->supported && !out->supported) ||
            (b->supported == out->supported && !skipped && best_skipped) ||
            (b->supported == out->supported && skipped == best_skipped &&
             b->signal_dbm > out->signal_dbm)) {
            *out = *b;
            found = true;
        }
    }
    spin_unlock_irqrestore(&sta.lock, flags);
    return found;
}

/* ------------------------------------------------------- sending frames -- */

static int send_frame(const uint8_t *frame, size_t length)
{
    if (sta.hw == NULL || !sta.device_ok)
        return -ENODEV;
    int err = sta.hw->ops->tx(sta.hw, frame, length);
    if (err < 0)
        wifi_trace("tx of a %lu-byte frame failed: %s", (uint64_t)length, error_name(err));
    return err;
}

static void mgmt_header(uint8_t *f, uint8_t subtype, const uint8_t *da)
{
    memset(f, 0, WLAN_HDR_LEN);
    f[0] = subtype;
    memcpy(f + 4, da, 6);
    memcpy(f + 10, sta.hw->mac, 6);
    memcpy(f + 16, sta.ap.bssid, 6);
    le16_put(f + 22, (uint16_t)(sta.sequence++ << 4));
}

static void send_deauth(uint16_t reason)
{
    uint8_t f[WLAN_HDR_LEN + 2];
    mgmt_header(f, WLAN_MGMT_DEAUTH, sta.ap.bssid);
    le16_put(f + WLAN_HDR_LEN, reason);
    wifi_trace("tx deauthentication, reason %u", reason);
    send_frame(f, sizeof f);
}

static void send_auth(void)
{
    uint8_t f[WLAN_HDR_LEN + 6];
    mgmt_header(f, WLAN_MGMT_AUTH, sta.ap.bssid);
    le16_put(f + WLAN_HDR_LEN, WLAN_AUTH_OPEN);
    le16_put(f + WLAN_HDR_LEN + 2, 1);          /* transaction 1 */
    le16_put(f + WLAN_HDR_LEN + 4, 0);
    wifi_trace("tx authentication (open system), try %u", sta.tries);
    send_frame(f, sizeof f);
}

/* Our RSN element: CCMP for both, PSK, no capabilities. */
static void build_own_rsn(void)
{
    uint8_t *e = sta.own_rsn_ie;
    static const uint8_t ie[] = {
        WLAN_EID_RSN, 20, 1, 0,             /* version 1 */
        0x00, 0x0F, 0xAC, 4,                /* group: CCMP */
        1, 0, 0x00, 0x0F, 0xAC, 4,          /* one pairwise: CCMP */
        1, 0, 0x00, 0x0F, 0xAC, 2,          /* one AKM: PSK */
        0, 0,                               /* capabilities */
    };
    memcpy(e, ie, sizeof ie);
    sta.own_rsn_ie_len = sizeof ie;
}

static void send_assoc(void)
{
    uint8_t f[256];
    mgmt_header(f, WLAN_MGMT_ASSOC_REQ, sta.ap.bssid);
    size_t n = WLAN_HDR_LEN;
    uint16_t cap = WLAN_CAP_ESS | (sta.secure ? WLAN_CAP_PRIVACY : 0) |
                   (sta.ap.capability & (WLAN_CAP_SHORT_PREAMBLE | WLAN_CAP_SHORT_SLOT));
    le16_put(f + n, cap);
    le16_put(f + n + 2, 10);                    /* listen interval, in beacons */
    n += 4;
    f[n++] = WLAN_EID_SSID;
    f[n++] = (uint8_t)sta.target_ssid_len;
    memcpy(f + n, sta.target_ssid, sta.target_ssid_len);
    n += sta.target_ssid_len;
    /* The AP's legacy rates (bit 7 marks its "basic" ones): we can do all
     * of them. Membership selectors (HT/VHT/...-only: 0xFA-0xFF) are not
     * rates and are left out. */
    uint8_t rates[WIFI_RATES_MAX];
    size_t count = 0;
    for (size_t i = 0; i < sta.ap.rate_count; i++)
        if (sta.ap.rates[i] < 0xFA)
            rates[count++] = sta.ap.rates[i];
    if (count == 0) {
        static const uint8_t g[] = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };
        memcpy(rates, g, sizeof g);
        count = sizeof g;
    }
    f[n++] = WLAN_EID_RATES;
    f[n++] = (uint8_t)(count < 8 ? count : 8);
    for (size_t i = 0; i < count && i < 8; i++)
        f[n++] = rates[i];
    if (count > 8) {
        f[n++] = WLAN_EID_EXT_RATES;
        f[n++] = (uint8_t)(count - 8);
        for (size_t i = 8; i < count; i++)
            f[n++] = rates[i];
    }
    if (sta.secure) {
        memcpy(f + n, sta.own_rsn_ie, sta.own_rsn_ie_len);
        n += sta.own_rsn_ie_len;
    }
    wifi_trace("tx association request (%lu bytes, %lu rates%s), try %u", (uint64_t)n,
               (uint64_t)count, sta.secure ? ", RSN: CCMP/PSK" : "", sta.tries);
    send_frame(f, n);
}

/* A data frame to the AP. `payload` starts with nothing: the LLC/SNAP
 * header and the type are added here. Encrypted once the PTK is in use. */
static int send_data(const uint8_t *dest, uint16_t type, const uint8_t *payload, size_t length)
{
    static uint8_t plain[WLAN_FRAME_MAX], frame[WLAN_FRAME_MAX];
    if (length + 8 > CCMP_PLAIN_MAX ||
        length + 8 + WLAN_HDR_LEN + CCMP_HDR_LEN + CCMP_MIC_LEN > sizeof frame)
        return -EMSGSIZE;
    uint8_t *h = frame;
    memset(h, 0, WLAN_HDR_LEN);
    h[0] = WLAN_DATA;
    h[1] = WLAN_FC1_TO_DS | (sta.ptk_installed ? WLAN_FC1_PROTECTED : 0);
    memcpy(h + 4, sta.ap.bssid, 6);
    memcpy(h + 10, sta.hw->mac, 6);
    memcpy(h + 16, dest, 6);
    le16_put(h + 22, (uint16_t)(sta.sequence++ << 4));
    static const uint8_t snap[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };
    memcpy(plain, snap, 6);
    plain[6] = (uint8_t)(type >> 8);
    plain[7] = (uint8_t)type;
    memcpy(plain + 8, payload, length);
    size_t body = length + 8;
    if (sta.ptk_installed) {
        /* The key's packet numbers never wrap (wpa_crypto.h): close to
         * the end the thread fetches new keys (renew_keys), and past it
         * nothing more goes out under this key. */
        uint64_t pn;
        enum ccmp_pn_step step = ccmp_next_pn(&sta.tx_pn, &pn);
        if (step == CCMP_PN_EXHAUSTED) {
            sta.renew_keys = true;
            __atomic_fetch_add(&sta.dev.tx_dropped, 1, __ATOMIC_RELAXED);
            return -ENOKEY;
        }
        if (step == CCMP_PN_RENEW)
            sta.renew_keys = true;
        uint64_t t = timer_uptime_ns();
        int sealed = ccmp_encrypt(sta.ptk.tk, pn, 0, h, WLAN_HDR_LEN, plain, body,
                                  frame + WLAN_HDR_LEN, sizeof frame - WLAN_HDR_LEN);
        sta.round_crypto_ns += timer_uptime_ns() - t;
        if (sealed < 0) {
            /* Every argument is ours and was checked above: a bug. */
            wifi_log(KLOG_FAIL, "CCMP refused a %lu-byte frame (%s): not sent",
                     (uint64_t)body, error_name(sealed));
            return sealed;
        }
        body = (size_t)sealed;
    } else {
        memcpy(frame + WLAN_HDR_LEN, plain, body);
    }
    sta.last_traffic_ms = timer_uptime_ms();
    return send_frame(frame, WLAN_HDR_LEN + body);
}

static void send_eapol(const uint8_t *eapol, size_t length, const char *what)
{
    wifi_trace("tx EAPOL-Key %s (%lu bytes%s)", what, (uint64_t)length,
               sta.ptk_installed ? ", encrypted" : "");
    send_data(sta.ap.bssid, ETHERTYPE_EAPOL, eapol, length);
}

/* ------------------------------------------------- the connection steps -- */

static void forget_keys(void)
{
    secure_zero(&sta.ptk, sizeof sta.ptk);
    secure_zero(sta.gtk, sizeof sta.gtk);
    sta.ptk_installed = sta.gtk_installed = sta.msg2_sent = false;
    sta.replay = 0;
    sta.tx_pn = 0;
    sta.renew_keys = false;
    if (sta.handshake != 0) {
        net_service_handshake_end(sta.handshake);
        sta.handshake = 0;
        uint64_t flags = spin_lock_irqsave(&sta.lock);
        sta.handshake_current = 0;
        spin_unlock_irqrestore(&sta.lock, flags);
    }
    memset(sta.rx_pn, 0, sizeof sta.rx_pn);
    memset(sta.rx_pn_group, 0, sizeof sta.rx_pn_group);
}

/*
 * Power saving while connected (K399). The decision about WHEN to doze is
 * the device's (its firmware watches the traffic and the AP's beacons);
 * the station only says whether it may: when connected with the keys in
 * (never during the handshake, whose frames must not wait for a beacon),
 * unless the setting or the boot option says no. A driver that refuses
 * leaves the radio awake - slower to drain the battery, never wrong.
 */
static bool power_save_wanted(void)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    bool off = sta.ps_off_saved;
    spin_unlock_irqrestore(&sta.lock, flags);
    return !off && !power_save_boot_off() && sta.state == ST_CONNECTED &&
           sta.hw != NULL && sta.device_ok && sta.hw->ops->power_save != NULL;
}

static void apply_power_save(void)
{
    bool want = power_save_wanted();
    if (want == sta.ps_active)
        return;
    int err = sta.hw->ops->power_save(sta.hw, want);
    if (err < 0) {
        wifi_log(KLOG_WARN, "the adapter could not switch power saving %s (%s): it stays "
                 "awake", want ? "on" : "off", error_name(err));
        sta.ps_active = false;
    } else {
        sta.ps_active = want;
        wifi_log(KLOG_INFO, "power saving %s", want ? "on: the radio may doze between "
                 "beacons" : "off: the radio stays awake");
    }
    publish();
}

/* Leave the AP: tell it (if it knows us), undo the driver's state. */
static void leave(uint16_t reason, bool tell_ap)
{
    if (sta.state >= ST_AUTH && sta.hw != NULL && sta.device_ok) {
        if (tell_ap)
            send_deauth(reason);
        if (sta.ps_active && sta.hw->ops->power_save != NULL)
            (void)sta.hw->ops->power_save(sta.hw, false);   /* awake to leave */
        sta.hw->ops->leave(sta.hw);
    }
    sta.ps_active = false;
    bool was_up = sta.state == ST_CONNECTED;
    sta.state = ST_IDLE;
    forget_keys();
    set_link(false);
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    ring_clear(&sta.to_air);
    ring_clear(&sta.to_stack);
    spin_unlock_irqrestore(&sta.lock, flags);
    if (was_up)
        wifi_log(KLOG_INFO, "disconnected from %s", target_name());
}

/* Reasons worth trying again by ourselves. */
static bool transient(uint32_t reason)
{
    return reason == NET_WIFI_FAIL_TIMEOUT || reason == NET_WIFI_FAIL_LOST ||
           reason == NET_WIFI_FAIL_KICKED || reason == NET_WIFI_FAIL_NOT_FOUND ||
           reason == NET_WIFI_FAIL_DEVICE || reason == NET_WIFI_FAIL_HANDSHAKE;
}

static void fail(uint32_t reason, uint16_t deauth_reason, const char *format, ...)
    __attribute__((format(printf, 3, 4)));

/* The pause between later reconnect tries: RECONNECT_PAUSE_MS, shortened
 * only by the tests (wifi_test_set_reconnect_pause), which can't wait 3
 * minutes a try. */
static uint32_t reconnect_pause_ms = RECONNECT_PAUSE_MS;

void wifi_test_set_reconnect_pause(uint32_t ms)
{
    reconnect_pause_ms = ms != 0 ? ms : RECONNECT_PAUSE_MS;
}

/* For the test runner (src/test/ktest_knobs.c): the real pause back after
 * every test; true if a test's pause was still set. */
bool wifi_test_reconnect_pause_disarm(void)
{
    bool was = reconnect_pause_ms != RECONNECT_PAUSE_MS;
    reconnect_pause_ms = RECONNECT_PAUSE_MS;
    return was;
}

static void fail(uint32_t reason, uint16_t deauth_reason, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    kvsnprintf(sta.message, sizeof sta.message, format, args);
    va_end(args);
    bool tell = deauth_reason != 0 && sta.state >= ST_ASSOC;
    wifi_log(KLOG_WARN, "%s (in step: %s)", sta.message, state_names[sta.state]);
    leave(deauth_reason ? deauth_reason : WLAN_REASON_DEAUTH_LEAVING, tell);
    sta.failed = true;
    sta.fail_reason = reason;
    /* Retry by ourselves. A first attempt: twice, for passing trouble
     * only. A connection that worked and was lost: RECONNECT_TRIES times
     * (owner, 30 December 2026), even after "wrong password" (K1065: the
     * password was right minutes ago, so forged frames are the likelier
     * cause), then give up as Disconnect does - auto-connect paused too,
     * until the person connects or switches Wi-Fi off and on. Never while
     * the driver says the device is unusable (it gave up restarting its
     * firmware): switching Wi-Fi off and on is the way back. */
    if (sta.want_connected && !sta.device_problem && !sta.was_connected &&
        transient(reason) && sta.reconnects < 2) {
        static const uint32_t pauses[] = { 1000, 3000 };
        uint32_t pause = pauses[sta.reconnects];
        sta.reconnects++;
        sta.reconnect_at = timer_uptime_ms() + pause;
        wifi_log(KLOG_INFO, "will try %s again in %u s (attempt %u)", target_name(),
                 pause / 1000, sta.reconnects + 1);
    } else if (sta.want_connected && !sta.device_problem && sta.was_connected &&
               reason != NET_WIFI_FAIL_UNSUPPORTED && sta.reconnects < RECONNECT_TRIES) {
        uint32_t pause = sta.reconnects == 0 ? RECONNECT_FIRST_MS : reconnect_pause_ms;
        sta.reconnects++;
        sta.reconnect_at = timer_uptime_ms() + pause;
        wifi_log(KLOG_INFO, "will try %s again in %u s (try %u of %u)", target_name(),
                 pause / 1000, sta.reconnects, RECONNECT_TRIES);
    } else {
        if (sta.want_connected && sta.was_connected && sta.reconnects >= RECONNECT_TRIES) {
            /* Given up: the reason stays the last failure's, the message
             * says what happened and how to try again. */
            sta.auto_paused = true;
            sta.scan_for_auto = false;
            char last[sizeof sta.message];
            strlcpy(last, sta.message, sizeof last);
            ksnprintf(sta.message, sizeof sta.message,
                      "%s: gave up after %u tries (%s); connect again to retry",
                      target_name(), RECONNECT_TRIES, last);
            wifi_log(KLOG_WARN, "%s", sta.message);
        }
        sta.want_connected = false;
    }
    publish();
}

static void start_scan(const uint8_t *ssid, size_t ssid_len)
{
    if (sta.scanning || sta.hw == NULL || !sta.device_ok || !sta.radio_on)
        return;
    if (sta.device_problem) {
        if (sta.state == ST_SEARCH)
            fail(NET_WIFI_FAIL_DEVICE, 0, "%s", sta.device_message);
        return;
    }
    int err = sta.hw->ops->scan(sta.hw, ssid, ssid_len);
    if (err < 0) {
        wifi_log(KLOG_WARN, "the scan could not start: %s", error_name(err));
        if (sta.state == ST_SEARCH)
            fail(NET_WIFI_FAIL_DEVICE, 0, "The Wi-Fi adapter could not scan (%s)",
                 error_name(err));
        return;
    }
    sta.scanning = true;
    sta.scan_deadline = timer_uptime_ms() + SCAN_TIMEOUT_MS;
    char name[NET_WIFI_SSID_MAX + 1];
    ssid_text(ssid, ssid_len, name, sizeof name);
    wifi_log(KLOG_INFO, "scan started (%s)", ssid_len ? name : "all networks");
    publish();
}

/* K1065: no handshake failures counted, no AP passed over. */
static void strikes_clear(void)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    sta.strikes = 0;
    sta.skip_until = 0;
    spin_unlock_irqrestore(&sta.lock, flags);
}

static void connected(void)
{
    strikes_clear();
    sta.state = ST_CONNECTED;
    sta.failed = false;
    sta.fail_reason = NET_WIFI_FAIL_NONE;
    sta.was_connected = true;
    sta.reconnects = 0;
    sta.last_beacon_ms = timer_uptime_ms();
    if (sta.save_on_success) {
        remember_network();
        sta.save_on_success = false;
    }
    wifi_log(KLOG_OK, "connected to %s (" MAC_FMT ", channel %u, %d dBm, %s%s)", target_name(),
             MAC_ARGS(sta.ap.bssid), sta.ap.channel, sta.ap.signal_dbm,
             wifi_security_name(sta.ap.security),
             !sta.secure ? "" : aes_hardware() ? ", CCMP with AES-NI" : ", CCMP in software");
    set_link(true);
    apply_power_save();
    publish();
}

/* Start talking to this AP. */
static void join(const struct wifi_bss *bss)
{
    const char *why = wifi_unsupported_reason(bss);
    if (why != NULL) {
        fail(NET_WIFI_FAIL_UNSUPPORTED, 0, "%s: %s", target_name(), why);
        return;
    }
    sta.secure = bss->security != NET_WIFI_SEC_OPEN;
    if (sta.secure && !sta.has_pmk) {
        sta.want_connected = false;
        fail(NET_WIFI_FAIL_PASSWORD, 0, "%s needs a password", target_name());
        return;
    }
    if (!sta.secure && sta.has_pmk) {
        /* We have a password for this name, so the real network is
         * protected. An open one with the same name is an impostor (or the
         * owner removed the password - then forgetting the network and
         * joining it again fixes it). Never fall back to no encryption. */
        sta.want_connected = false;
        wifi_log(KLOG_WARN, "%s answers without encryption, but we have a password for it. "
                 "If its owner removed the password, forget the network and join it again",
                 target_name());
        fail(NET_WIFI_FAIL_AUTH, 0, "%s is open but has a password: an impostor?",
             target_name());
        return;
    }
    sta.ap = *bss;
    forget_keys();
    if (sta.secure)
        build_own_rsn();
    wifi_log(KLOG_INFO, "joining %s: " MAC_FMT ", channel %u, %d dBm, %s, beacon %u TU",
             target_name(), MAC_ARGS(bss->bssid), bss->channel, bss->signal_dbm,
             wifi_security_name(bss->security), bss->beacon_interval);
    int err = sta.hw->ops->join(sta.hw, bss);
    if (err < 0) {
        fail(NET_WIFI_FAIL_DEVICE, 0, "The Wi-Fi adapter could not tune to %s (%s)",
             target_name(), error_name(err));
        return;
    }
    sta.state = ST_AUTH;
    sta.tries = 1;
    sta.deadline = timer_uptime_ms() + AUTH_TIMEOUT_MS;
    send_auth();
    publish();
}

/* Connect to the target network: from the scan list, or scan for it. */
static void begin_connect(void)
{
    struct wifi_bss bss;
    sta.failed = false;
    if (bss_best(sta.target_ssid, sta.target_ssid_len, sta.has_pmk, &bss)) {
        join(&bss);
        return;
    }
    sta.state = ST_SEARCH;
    sta.scan_for_search = true;
    if (!sta.scanning)
        start_scan(sta.target_ssid, sta.target_ssid_len);
    publish();
}

/*
 * The pairwise key's packet numbers are nearly used up (send_data,
 * ccmp_next_pn): connect again, which makes new keys with a fresh count.
 * A packet number past 2^48 - 1 would wrap the 48-bit field to a small
 * one used long ago under the same key: CCM's key stream would repeat,
 * which gives away the plaintext of both frames. 2^48 frames take years
 * even at full speed, so this is rare; it must still be right.
 *
 * Why connect again rather than ask the access point for a new pairwise
 * key (an EAPOL-Key request, 802.11-2020 12.7.2): an AP may ignore such a
 * request, and the request would be one more frame netk builds and the
 * AP must answer correctly. Leaving and joining again works with every
 * AP, and the gap - a second or so - comes once in years. It is not a
 * failure: no message for the person, the connection simply comes back.
 */
static void renew_keys(void)
{
    sta.renew_keys = false;
    if (sta.state < ST_HANDSHAKE || !sta.ptk_installed)
        return;
    wifi_log(KLOG_INFO, "the pairwise key's packet numbers are nearly used up (%llu): "
             "connecting to %s again for new keys", (unsigned long long)sta.tx_pn,
             target_name());
    leave(WLAN_REASON_DEAUTH_LEAVING, true);
    sta.want_connected = true;
    sta.reconnects = 0;
    begin_connect();
}

static void scan_finished(bool aborted)
{
    sta.scanning = false;
    bss_expire();
    size_t count;
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    count = sta.bss_count;
    spin_unlock_irqrestore(&sta.lock, flags);
    wifi_log(KLOG_INFO, "scan %s: %lu network(s) in the list", aborted ? "stopped" : "done",
             (uint64_t)count);
    if (sta.state == ST_SEARCH && sta.scan_for_search) {
        sta.scan_for_search = false;
        struct wifi_bss bss;
        if (bss_best(sta.target_ssid, sta.target_ssid_len, sta.has_pmk, &bss))
            join(&bss);
        else if (sta.has_pmk && bss_best(sta.target_ssid, sta.target_ssid_len, false, &bss))
            join(&bss);                 /* only an open one: join() refuses, and says why */
        else
            fail(NET_WIFI_FAIL_NOT_FOUND, 0, "%s was not found", target_name());
    } else if (sta.scan_for_auto && sta.state == ST_IDLE && !sta.want_connected &&
               !sta.auto_paused) {
        sta.scan_for_auto = false;
        /* Connect to the saved network in range with the highest priority
         * (the strongest of those), leaving out the ones not to be joined
         * by themselves (wifi_auto_better). */
        static struct saved_network list[NET_WIFI_KNOWN_MAX];
        struct wifi_bss best = { 0 }, b;
        bool found = false;
        struct saved_network chosen = { 0 };
        flags = spin_lock_irqsave(&sta.lock);
        size_t saved = sta.saved_count;
        memcpy(list, sta.saved, saved * sizeof list[0]);
        spin_unlock_irqrestore(&sta.lock, flags);
        for (size_t i = 0; i < saved; i++) {
            if (list[i].no_auto)
                continue;
            bool have = bss_best(list[i].ssid, list[i].ssid_len, !list[i].open, &b);
            if (have && b.supported &&
                (!found || wifi_auto_better(list[i].priority, b.signal_dbm, chosen.priority,
                                            best.signal_dbm))) {
                best = b;
                chosen = list[i];
                found = true;
            }
        }
        secure_zero(list, sizeof list);
        if (found) {
            memcpy(sta.target_ssid, chosen.ssid, chosen.ssid_len);
            sta.target_ssid_len = chosen.ssid_len;
            memcpy(sta.pmk, chosen.pmk, WPA_PMK_LEN);
            sta.has_pmk = !chosen.open;
            sta.want_connected = true;
            sta.was_connected = false;
            sta.reconnects = 0;
            /* K1065: a first attempt counts strikes for the network, so
             * none may come from an earlier attempt on another one. */
            strikes_clear();
            sta.save_on_success = false;
            wifi_log(KLOG_INFO, "saved network %s is in range: connecting", target_name());
            join(&best);
            secure_zero(&chosen, sizeof chosen);
        }
    }
    publish();
}

/* ------------------------------------------- the handshake, with netk -- */

/* A group key with its RSC (the AP's packet number for it, 6 bytes,
 * little-endian). The SAME key again - a repeated message - keeps the
 * packet number we had: setting it back would let old broadcasts be
 * replayed (KRACK on the group key, CVE-2017-13080). A new key starts at
 * the RSC. Kept here, not in netk: it guards the kernel's own counters. */
static void install_gtk(const uint8_t *gtk, size_t gtk_len, unsigned gtk_id, const uint8_t *rsc6)
{
    if (sta.gtk_installed && sta.gtk_id == gtk_id && sta.gtk_len == gtk_len &&
        constant_time_equal(sta.gtk, gtk, gtk_len))
        return;
    uint64_t rsc = 0;
    for (int i = 5; i >= 0; i--)
        rsc = rsc << 8 | rsc6[i];
    memcpy(sta.gtk, gtk, gtk_len);
    sta.gtk_len = gtk_len;
    sta.gtk_id = gtk_id;
    sta.gtk_installed = true;
    sta.rx_pn_group[gtk_id & 3] = rsc ? rsc - 1 : 0;
}

/* What netk needs for this connection's handshake (wiped by the caller). */
static void handshake_state(struct net_svc_handshake *h)
{
    memset(h, 0, sizeof *h);
    memcpy(h->pmk, sta.pmk, sizeof h->pmk);
    memcpy(h->aa, sta.ap.bssid, 6);
    memcpy(h->spa, sta.hw->mac, 6);
    memcpy(h->own_rsn, sta.own_rsn_ie, sta.own_rsn_ie_len);
    h->own_rsn_len = (uint8_t)sta.own_rsn_ie_len;
    size_t ap = sta.ap.rsn_ie_len <= NET_SVC_RSN_MAX ? sta.ap.rsn_ie_len : 0;
    memcpy(h->ap_rsn, sta.ap.rsn_ie, ap);
    h->ap_rsn_len = (uint8_t)ap;
    if (sta.ptk_installed) {
        memcpy(h->kck, sta.ptk.kck, sizeof h->kck);
        memcpy(h->kek, sta.ptk.kek, sizeof h->kek);
        h->replay = sta.replay;
    }
}

/* Associated with a WPA2 network: the handshake is netk's from here. */
static void begin_handshake(void)
{
    struct net_svc_handshake h;
    handshake_state(&h);
    sta.handshake = net_service_handshake_begin(sta.dev.index, &h);
    secure_zero(&h, sizeof h);
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    sta.handshake_current = sta.handshake;
    spin_unlock_irqrestore(&sta.lock, flags);
    if (!net_service_attached())
        wifi_log(KLOG_WARN, "handshake: the network service (netk) is not running; "
                 "waiting %u s for it", HANDSHAKE_MS / 1000);
}

/* netk answered a message 1 and the same netk is still there: silence
 * from the access point since then means it didn't like our MIC - a
 * wrong password. A netk that ended in between lost its nonces, so the
 * AP's message 3 went unanswered: no verdict on the password. */
static bool netk_answered(void)
{
    return sta.msg2_sent && sta.msg2_generation == net_service_generation();
}

/*
 * K1065: the handshake ended after netk answered message 1 (so the AP had
 * our nonce): by the AP's silence until HANDSHAKE_MS ran out, or by a
 * deauthentication or disassociation with reason `rx_reason` (0: none,
 * the silence). Before K1065 either was "wrong password" at once, with
 * no retry: one forged deauthentication frame (anyone in radio range can
 * send one - the station has no PMF), or an impostor AP with the
 * network's name that never sends message 3, made Kovalen tell the person
 * their password was wrong and stop.
 *
 * What counts as a STRIKE against this AP: its silence, or a reason that
 * says the handshake failed - 14 (MIC failure), 15 (4-way handshake
 * timeout), 23 (802.1X authentication failed): what an AP that rejects
 * our MIC sends. Any other reason (3 "leaving", 1 "unspecified" ...) in
 * the middle of a handshake is no evidence about the password: the
 * failure is NET_WIFI_FAIL_HANDSHAKE, tried again. PASSWORD_STRIKES in a
 * row - and only then - is NET_WIFI_FAIL_PASSWORD. Each failure passes
 * the AP over for SKIP_BSS_MS when the network has another in range
 * (bss_best), so an impostor that is louder than the real AP is left
 * behind after one try.
 *
 * Where the strikes are counted (fresh review of K1065). A FIRST attempt
 * (no connection to the network has worked yet) counts them for the
 * network, whichever of its APs failed: counted per AP, a network of two
 * APs and a wrong password went AP 1 (one strike), AP 2 (passed over to,
 * one strike again), AP 1 - and the first attempt's two retries ran out
 * on "did not finish the key handshake", never "wrong password". Every
 * AP of the network refusing our MIC is the evidence a wrong password
 * gives; an impostor's silence costs one strike, and the real AP then
 * either lets us in (the password was right) or adds the second. ONCE A
 * CONNECTION WORKED the password was right minutes ago, so strikes count
 * per AP, as before: strikes from different APs then point at forged
 * frames or an impostor more than at the password (and fail() tries a
 * lost connection RECONNECT_TRIES times whatever the reason).
 *
 * What stays possible: an attacker who forges a reason-15 frame at each
 * try still reaches "wrong password" after PASSWORD_STRIKES tries; only
 * PMF (802.11w) protects deauthentication frames, a missing capability
 * (PLAN.md, K1065).
 */
static void handshake_failed(uint16_t rx_reason)
{
    bool strike = rx_reason == 0 || rx_reason == WLAN_REASON_MIC_FAILURE ||
                  rx_reason == WLAN_REASON_4WAY_TIMEOUT ||
                  rx_reason == WLAN_REASON_8021X_FAILED;
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    memcpy(sta.skip_bssid, sta.ap.bssid, 6);
    sta.skip_until = timer_uptime_ms() + SKIP_BSS_MS;
    if (strike) {
        if (sta.strikes == 0 ||
            (sta.was_connected && memcmp(sta.strike_bssid, sta.ap.bssid, 6) != 0)) {
            memcpy(sta.strike_bssid, sta.ap.bssid, 6);
            sta.strikes = 0;
        }
        sta.strikes++;
    }
    unsigned strikes = sta.strikes;
    spin_unlock_irqrestore(&sta.lock, flags);
    uint16_t leave_reason = rx_reason == 0 ? WLAN_REASON_4WAY_TIMEOUT : 0;
    if (strike && strikes >= PASSWORD_STRIKES) {
        fail(NET_WIFI_FAIL_PASSWORD, leave_reason,
             "%s did not accept the password (%u tries; check it and try again)",
             target_name(), strikes);
    } else if (rx_reason == 0) {
        fail(NET_WIFI_FAIL_HANDSHAKE, leave_reason,
             "%s did not finish the key handshake (a wrong password, interference or "
             "an impostor)", target_name());
    } else {
        fail(NET_WIFI_FAIL_HANDSHAKE, leave_reason,
             "%s ended the key handshake (reason %u)", target_name(), rx_reason);
    }
}

static void service_eapol(const struct service_command *c)
{
    if (sta.state != ST_HANDSHAKE && sta.state != ST_CONNECTED)
        return;
    send_eapol(c->frame, c->length, "from netk");
    if (sta.state == ST_HANDSHAKE) {
        if (!sta.msg2_sent)
            wifi_log(KLOG_INFO, "handshake: netk answered the access point's message 1");
        /* netk answered a message 1 (or sent message 4): the AP has our
         * nonce now, so silence from here on means a wrong password. */
        sta.msg2_sent = true;
        sta.msg2_generation = c->generation;
        sta.deadline = timer_uptime_ms() + HANDSHAKE_MS;
    }
}

static void service_keys(const struct net_svc_keys *k)
{
    if (sta.state != ST_HANDSHAKE && sta.state != ST_CONNECTED)
        return;
    bool pairwise = k->what & NET_SVC_KEYS_PAIRWISE;
    if (!pairwise && !sta.ptk_installed) {
        wifi_trace("netk: a group key before the pairwise keys: ignored");
        return;
    }
    /* Checked here as well as in netk, which reads what strangers send
     * and may be wrong: once keys are in, every install must come with
     * a replay counter that moved on (a replayed group key message must
     * not put an old group key back). */
    if (sta.ptk_installed && k->replay <= sta.replay) {
        wifi_log(KLOG_WARN, "netk: keys with an old replay counter (%llu, last %llu): ignored",
                 (unsigned long long)k->replay, (unsigned long long)sta.replay);
        return;
    }
    if (pairwise && sta.ptk_installed &&
        constant_time_equal(sta.ptk.tk, k->tk, WPA_TK_LEN)) {
        /* The same pairwise key again: keep the packet numbers. Starting
         * them over under the same key would reuse CCMP's keystream - the
         * KRACK attack (CVE-2017-13077). netk shouldn't ask; if it does,
         * the kernel still says no. */
        wifi_log(KLOG_WARN, "netk: the pairwise key in use, installed again: packet "
                            "numbers kept (key reinstallation refused)");
        pairwise = false;
    } else if (pairwise) {
        /* New pairwise keys from now on (message 4 went out before them,
         * as the old keys - or none - protect it): fresh packet numbers. */
        memcpy(sta.ptk.kck, k->kck, WPA_KCK_LEN);
        memcpy(sta.ptk.kek, k->kek, WPA_KEK_LEN);
        memcpy(sta.ptk.tk, k->tk, WPA_TK_LEN);
        sta.ptk_installed = true;
        sta.tx_pn = 0;
        sta.renew_keys = false;         /* (the AP renewed them first)  */
        memset(sta.rx_pn, 0, sizeof sta.rx_pn);
    }
    if (k->what & NET_SVC_KEYS_GROUP)
        install_gtk(k->gtk, k->gtk_len, k->gtk_id, k->rsc);
    sta.replay = k->replay;
    struct net_svc_handshake h;
    handshake_state(&h);
    net_service_handshake_update(sta.handshake, &h);
    secure_zero(&h, sizeof h);
    if (pairwise && sta.state == ST_HANDSHAKE)
        wifi_log(KLOG_OK, "handshake complete: keys installed (CCMP, in software)");
    else if (pairwise)
        wifi_log(KLOG_INFO, "new pairwise keys installed (the AP renewed them)");
    else if (k->what & NET_SVC_KEYS_GROUP)
        wifi_log(KLOG_INFO, "new group key %u installed", k->gtk_id);
    if (sta.state == ST_HANDSHAKE && sta.ptk_installed && sta.gtk_installed)
        connected();
}

static void service_failed(const struct service_command *c)
{
    if (sta.state != ST_HANDSHAKE && sta.state != ST_CONNECTED)
        return;
    if (c->reason == NET_WIFI_FAIL_PASSWORD)
        fail(NET_WIFI_FAIL_PASSWORD, WLAN_REASON_4WAY_TIMEOUT,
             "%s did not accept the password (%s)", target_name(), c->message);
    else
        fail(NET_WIFI_FAIL_AUTH, WLAN_REASON_IE_MISMATCH,
             "The handshake with %s failed (%s)", target_name(), c->message);
}

/* netk's commands, in the order it sent them. */
static void handle_service(void)
{
    static struct service_command c;
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&sta.lock);
        if (sta.service_count == 0) {
            spin_unlock_irqrestore(&sta.lock, flags);
            break;
        }
        struct service_command *q = &sta.service[sta.service_head];
        c = *q;
        secure_zero(q, sizeof *q);
        sta.service_head = (sta.service_head + 1) % SERVICE_SLOTS;
        sta.service_count--;
        spin_unlock_irqrestore(&sta.lock, flags);
        if (c.handshake != 0 && c.handshake == sta.handshake) {
            switch (c.kind) {
            case SVC_EAPOL:  service_eapol(&c); break;
            case SVC_KEYS:   service_keys(&c.keys); break;
            case SVC_FAILED: service_failed(&c); break;
            }
        }
        secure_zero(&c, sizeof c);
    }
}

/* Queue a command from netk (its thread). */
static int service_queue(const struct service_command *c)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    int err = 0;
    if (c->handshake == 0 || c->handshake != sta.handshake_current) {
        err = -ESTALE;
    } else if (sta.service_count == SERVICE_SLOTS) {
        err = -EAGAIN;
    } else {
        sta.service[(sta.service_head + sta.service_count) % SERVICE_SLOTS] = *c;
        sta.service_count++;
        sta.requests |= REQ_SERVICE;
        sta.kicked = true;
        wait_queue_wake_all(&sta.wake);
    }
    spin_unlock_irqrestore(&sta.lock, flags);
    return err;
}

int wifi_service_eapol_send(uint32_t handshake, const uint8_t *frame, size_t size)
{
    static struct service_command c;    /* netk is one thread; the lock below
                                         * keeps two callers apart anyway  */
    static struct spinlock c_lock = SPINLOCK_INIT("wifi-svc");
    if (size == 0 || size > NET_SVC_EAPOL_MAX)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&c_lock);
    memset(&c, 0, sizeof c);
    c.kind = SVC_EAPOL;
    c.handshake = handshake;
    c.generation = net_service_generation();
    c.length = size;
    memcpy(c.frame, frame, size);
    int err = service_queue(&c);
    secure_zero(&c, sizeof c);
    spin_unlock_irqrestore(&c_lock, flags);
    return err;
}

int wifi_service_keys(const struct net_svc_keys *keys)
{
    static struct service_command c;
    static struct spinlock c_lock = SPINLOCK_INIT("wifi-svc");
    uint64_t flags = spin_lock_irqsave(&c_lock);
    memset(&c, 0, sizeof c);
    c.kind = SVC_KEYS;
    c.handshake = keys->handshake;
    c.keys = *keys;
    int err = service_queue(&c);
    secure_zero(&c, sizeof c);
    spin_unlock_irqrestore(&c_lock, flags);
    return err;
}

int wifi_service_failed(uint32_t handshake, uint32_t reason, const char *message)
{
    static struct service_command c;
    static struct spinlock c_lock = SPINLOCK_INIT("wifi-svc");
    uint64_t flags = spin_lock_irqsave(&c_lock);
    memset(&c, 0, sizeof c);
    c.kind = SVC_FAILED;
    c.handshake = handshake;
    c.reason = reason;
    strlcpy(c.message, message, sizeof c.message);
    int err = service_queue(&c);
    spin_unlock_irqrestore(&c_lock, flags);
    return err;
}

/* -------------------------------------------------- frames from the air -- */

static bool for_me(const uint8_t *a1)
{
    return memcmp(a1, sta.hw->mac, 6) == 0;
}

/*
 * K1071: a beacon (or probe response) naming the AP we are joined to. A
 * beacon carries no proof of who sent it (no 802.11w beacon protection
 * here), so anyone in radio range can send one with our AP's BSSID - to
 * rename it in the list, change what security it claims (a reconnect
 * would then refuse it, or the 4-way handshake's check of the AP's RSN
 * element would fail), or keep a lost AP looking alive. While we are
 * joined, our AP cannot change any of that without ending the
 * association, so such a beacon is not believed: it must be sent by the
 * BSS itself (transmitter = BSSID, as every AP's own beacons are), on our
 * channel, with our network's name (or none: a hidden network) and
 * exactly the security and RSN element we joined with. One that isn't
 * changes nothing - not the list, not the signal, not the beacon clock -
 * and is counted. (An AP that really switches channel or security drops
 * us; its beacons then stop counting as signs of life and the usual
 * beacon-loss reconnect finds it again.)
 */
static bool joined_ap_beacon_ok(const uint8_t *f, const struct wifi_bss *b)
{
    const uint8_t *name = sta.ap.ssid_len != 0 ? sta.ap.ssid : sta.target_ssid;
    size_t name_length = sta.ap.ssid_len != 0 ? sta.ap.ssid_len : sta.target_ssid_len;
    return memcmp(f + 10, b->bssid, 6) == 0 &&
           b->channel == sta.ap.channel &&
           (b->ssid_len == 0 ||
            (b->ssid_len == name_length && memcmp(b->ssid, name, name_length) == 0)) &&
           b->security == sta.ap.security && b->supported == sta.ap.supported &&
           b->rsn_ie_len == sta.ap.rsn_ie_len &&
           memcmp(b->rsn_ie, sta.ap.rsn_ie, b->rsn_ie_len) == 0;
}

static void handle_mgmt(const uint8_t *f, size_t length, int signal, unsigned channel)
{
    uint8_t subtype = f[0] & WLAN_FC_SUBTYPE_MASK;
    if (subtype == WLAN_MGMT_BEACON || subtype == WLAN_MGMT_PROBE_RESP) {
        struct wifi_bss b;
        if (!wifi_parse_bss(f, length, signal, channel, &b))
            return;
        bool ours = sta.state >= ST_AUTH && memcmp(b.bssid, sta.ap.bssid, 6) == 0;
        if (ours && !joined_ap_beacon_ok(f, &b)) {
            uint64_t n = __atomic_add_fetch(&sta.forged_beacons, 1, __ATOMIC_RELAXED);
            if ((n & (n - 1)) == 0)             /* 1, 2, 4, 8...: not a log flood */
                wifi_trace("a beacon naming our AP " MAC_FMT " but not matching it "
                           "(sender, channel %u, name or security): ignored (%lu so far)",
                           MAC_ARGS(b.bssid), b.channel, (unsigned long)n);
            return;
        }
        bss_update(&b);
        if (ours) {
            sta.last_beacon_ms = timer_uptime_ms();
            if (sta.ap.signal_dbm != b.signal_dbm) {
                sta.ap.signal_dbm = b.signal_dbm;
                publish();
            }
        }
        return;
    }
    /* Everything else must be from our AP, to us. */
    if (sta.state < ST_AUTH || length < WLAN_HDR_LEN || !for_me(f + 4) ||
        memcmp(f + 10, sta.ap.bssid, 6) != 0)
        return;
    const uint8_t *body = f + WLAN_HDR_LEN;
    size_t body_length = length - WLAN_HDR_LEN;
    switch (subtype) {
    case WLAN_MGMT_AUTH: {
        if (sta.state != ST_AUTH || body_length < 6)
            return;
        uint16_t algorithm = le16_get(body), transaction = le16_get(body + 2);
        uint16_t status = le16_get(body + 4);
        wifi_trace("rx authentication: algorithm %u, transaction %u, status %u", algorithm,
                   transaction, status);
        if (algorithm != WLAN_AUTH_OPEN || transaction != 2)
            return;
        if (status != WLAN_STATUS_SUCCESS) {
            fail(NET_WIFI_FAIL_AUTH, 0, "%s refused the authentication (status %u)",
                 target_name(), status);
            return;
        }
        wifi_log(KLOG_INFO, "authenticated with " MAC_FMT, MAC_ARGS(sta.ap.bssid));
        sta.state = ST_ASSOC;
        sta.tries = 1;
        sta.deadline = timer_uptime_ms() + ASSOC_TIMEOUT_MS;
        send_assoc();
        publish();
        return;
    }
    case WLAN_MGMT_ASSOC_RESP:
    case WLAN_MGMT_REASSOC_RESP: {
        if (sta.state != ST_ASSOC || body_length < 6)
            return;
        uint16_t status = le16_get(body + 2);
        uint16_t aid = le16_get(body + 4) & 0x3FFF;
        wifi_trace("rx association response: capabilities 0x%04x, status %u, AID %u",
                   le16_get(body), status, aid);
        if (status != WLAN_STATUS_SUCCESS) {
            fail(NET_WIFI_FAIL_ASSOC, 0, "%s refused the association (status %u)%s",
                 target_name(), status,
                 status == 27 || status == 18 ? ": it may require 802.11n/ac" : "");
            return;
        }
        sta.aid = aid;
        int err = sta.hw->ops->associated(sta.hw, &sta.ap, aid);
        if (err < 0) {
            fail(NET_WIFI_FAIL_DEVICE, WLAN_REASON_UNSPECIFIED,
                 "The Wi-Fi adapter failed after the association (%s)", error_name(err));
            return;
        }
        wifi_log(KLOG_INFO, "associated with %s, association id %u", target_name(), aid);
        if (!sta.secure) {
            connected();
            return;
        }
        sta.state = ST_HANDSHAKE;
        sta.deadline = timer_uptime_ms() + HANDSHAKE_MS;
        begin_handshake();
        publish();
        return;
    }
    case WLAN_MGMT_DEAUTH:
    case WLAN_MGMT_DISASSOC: {
        uint16_t reason = body_length >= 2 ? le16_get(body) : 0;
        const char *kind = subtype == WLAN_MGMT_DEAUTH ? "deauthenticated" : "disassociated";
        wifi_log(KLOG_WARN, "the AP %s us (reason %u) in step %s", kind, reason,
                 state_names[sta.state]);
        if (sta.state == ST_HANDSHAKE && netk_answered())
            handshake_failed(reason != 0 ? reason : WLAN_REASON_UNSPECIFIED);   /* K1065 */
        else if (sta.state == ST_CONNECTED)
            fail(NET_WIFI_FAIL_KICKED, 0, "%s ended the connection (reason %u)",
                 target_name(), reason);
        else
            fail(NET_WIFI_FAIL_AUTH, 0, "%s refused the connection (reason %u)",
                 target_name(), reason);
        return;
    }
    default:
        return;
    }
}

/* A unicast/group packet number must grow (replays are dropped). */
static bool pn_ok(uint64_t *last, uint64_t pn)
{
    if (pn <= *last)
        return false;
    *last = pn;
    return true;
}

static void handle_data(const uint8_t *f, size_t length)
{
    static uint8_t plain[WLAN_FRAME_MAX];
    if (sta.state < ST_HANDSHAKE)
        return;
    uint8_t fc1 = f[1];
    if ((fc1 & (WLAN_FC1_TO_DS | WLAN_FC1_FROM_DS)) != WLAN_FC1_FROM_DS)
        return;
    if (f[0] & WLAN_SUBTYPE_NODATA)
        return;                                     /* null frames */
    size_t header = wlan_header_length(f);
    if (length < header + 8)
        return;
    const uint8_t *a1 = f + 4, *a2 = f + 10, *a3 = f + 16;
    bool group = a1[0] & 1;
    if (memcmp(a2, sta.ap.bssid, 6) != 0 || (!group && !for_me(a1)))
        return;
    if (group && memcmp(a3, sta.hw->mac, 6) == 0)
        return;                                     /* our own broadcast, echoed */
    if ((fc1 & WLAN_FC1_MORE_FRAG) || (le16_get(f + 22) & 0x0F)) {
        __atomic_fetch_add(&sta.rx_dropped, 1, __ATOMIC_RELAXED);
        return;                                     /* fragments: not supported */
    }
    /* A-MSDU (several packets in one frame: QoS control bit 7) is never
     * asked for - we don't announce it - and the flag isn't protected by
     * CCMP, so an attacker can flip it to make a frame's data be read as
     * packets of its choosing (FragAttacks, CVE-2020-24588). Dropped. */
    if ((f[0] & WLAN_SUBTYPE_QOS) && (f[header - 2] & 0x80)) {
        __atomic_fetch_add(&sta.rx_dropped, 1, __ATOMIC_RELAXED);
        return;
    }
    unsigned tid = (f[0] & WLAN_SUBTYPE_QOS) ? (f[header - 2] & 0x0F) : 16;
    const uint8_t *body;
    size_t body_length;
    if (fc1 & WLAN_FC1_PROTECTED) {
        if (length < header + CCMP_HDR_LEN + CCMP_MIC_LEN)
            return;
        unsigned key_id = f[header + 3] >> 6;
        const uint8_t *key;
        uint64_t *last;
        if (!group) {
            if (!sta.ptk_installed)
                return;
            key = sta.ptk.tk;
            last = &sta.rx_pn[tid];
        } else {
            if (!sta.gtk_installed || key_id != sta.gtk_id)
                return;
            key = sta.gtk;
            last = &sta.rx_pn_group[key_id];
        }
        uint64_t pn, t = timer_uptime_ns();
        bool opened = ccmp_decrypt(key, f, header, f + header, length - header, plain,
                                   sizeof plain, &pn);
        sta.round_crypto_ns += timer_uptime_ns() - t;
        if (!opened) {
            netdev_count_rx_error(&sta.dev);
            wifi_trace("rx data frame failed the CCMP check (%s key)", group ? "group" : "pairwise");
            return;
        }
        if (!pn_ok(last, pn)) {
            __atomic_fetch_add(&sta.rx_dropped, 1, __ATOMIC_RELAXED);
            return;
        }
        body = plain;
        body_length = length - header - CCMP_HDR_LEN - CCMP_MIC_LEN;
    } else {
        if (sta.ptk_installed)
            return;                                 /* unprotected after the keys: refused */
        body = f + header;
        body_length = length - header;
    }
    /* LLC/SNAP (RFC 1042) or the bridge-tunnel variant. */
    if (body_length < 8 || body[0] != 0xAA || body[1] != 0xAA || body[2] != 0x03 ||
        body[3] != 0 || body[4] != 0 || (body[5] != 0 && body[5] != 0xF8))
        return;
    uint16_t type = (uint16_t)(body[6] << 8 | body[7]);
    if (type == ETHERTYPE_EAPOL) {
        /* The handshake is between the AP and us alone: an EAPOL frame
         * sent to everyone is not part of it (and anyone can send one). */
        if (!group && sta.handshake != 0)
            net_service_eapol_received(sta.handshake, body + 8, body_length - 8);
        return;
    }
    if (sta.state != ST_CONNECTED)
        return;
    sta.last_traffic_ms = timer_uptime_ms();
    sta.last_beacon_ms = sta.last_traffic_ms;       /* the AP is clearly there */
    uint8_t eth[ETH_FRAME_MAX];
    size_t payload = body_length - 8;
    if (payload + ETH_HEADER > sizeof eth)
        return;
    memcpy(eth, a1, 6);
    memcpy(eth + 6, a3, 6);
    eth[12] = (uint8_t)(type >> 8);
    eth[13] = (uint8_t)type;
    memcpy(eth + ETH_HEADER, body + 8, payload);
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    bool queued = ring_put(&sta.to_stack, eth, payload + ETH_HEADER, 0, 0);
    spin_unlock_irqrestore(&sta.lock, flags);
    if (!queued)
        __atomic_fetch_add(&sta.dev.rx_dropped, 1, __ATOMIC_RELAXED);
    netdev_kick();
}

static void handle_frame(const uint8_t *f, size_t length, int signal, unsigned channel)
{
    if (length < WLAN_HDR_LEN)
        return;
    switch (f[0] & WLAN_FC_TYPE_MASK) {
    case WLAN_FC_TYPE_MGMT:
        handle_mgmt(f, length, signal, channel);
        break;
    case WLAN_FC_TYPE_DATA:
        handle_data(f, length);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------- driver callbacks -- */

void wifi_hw_rx(struct wifi_hw *hw, const uint8_t *frame, size_t length, int signal_dbm,
                unsigned channel)
{
    if (hw != sta.hw)
        return;
    /* Under load data frames may fill the ring between two rounds; the
     * last RX_MGMT_RESERVE slots are kept for the rest - beacons (the
     * connection's sign of life), deauthentications, EAPOL's carriers
     * are management or must not wait behind a burst of data (K170). */
    bool data = length >= 2 && (frame[0] & WLAN_FC_TYPE_MASK) == WLAN_FC_TYPE_DATA;
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    bool ok = !(data && sta.rx.count >= sta.rx.slots - RX_MGMT_RESERVE) &&
              ring_put(&sta.rx, frame, length, signal_dbm, channel);
    spin_unlock_irqrestore(&sta.lock, flags);
    if (!ok)
        __atomic_fetch_add(&sta.rx_dropped, 1, __ATOMIC_RELAXED);
}

uint64_t wifi_test_round_max_ns(bool reset)
{
    uint64_t max = __atomic_load_n(&sta.round_max_ns, __ATOMIC_RELAXED);
    if (reset)
        __atomic_store_n(&sta.round_max_ns, 0, __ATOMIC_RELAXED);
    return max;
}

uint64_t wifi_test_forged_beacons(void)
{
    return __atomic_load_n(&sta.forged_beacons, __ATOMIC_RELAXED);
}

uint64_t wifi_test_rx_dropped(void)
{
    return __atomic_load_n(&sta.rx_dropped, __ATOMIC_RELAXED);
}

size_t wifi_test_rounds(struct wifi_test_round *out, size_t max, bool reset)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    size_t n = sta.round_count < max ? sta.round_count : max;
    for (size_t i = 0; i < n; i++)
        out[i] = sta.rounds[(sta.round_head + i) % WIFI_TEST_ROUNDS];
    if (reset)
        sta.round_head = sta.round_count = 0;
    spin_unlock_irqrestore(&sta.lock, flags);
    return n;
}

void wifi_test_set_tx_pn(uint64_t last)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    sta.test_tx_pn = last;
    spin_unlock_irqrestore(&sta.lock, flags);
    request(REQ_TEST_PN);
}

/* Scan ends and losses are flags the thread looks at after the poll. */
static bool scan_done_flag, scan_aborted_flag, lost_flag;

void wifi_hw_scan_done(struct wifi_hw *hw, bool aborted)
{
    if (hw != sta.hw)
        return;
    scan_done_flag = true;
    scan_aborted_flag = aborted;
}

void wifi_hw_lost(struct wifi_hw *hw)
{
    if (hw == sta.hw)
        lost_flag = true;
}

void wifi_hw_set_mac(struct wifi_hw *hw, const uint8_t mac[6])
{
    memcpy(hw->mac, mac, 6);
    if (hw == sta.hw && sta.created) {
        memcpy(sta.dev.mac, mac, 6);
        netdev_changed();
    }
}

void wifi_hw_kick(struct wifi_hw *hw)
{
    (void)hw;
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    sta.kicked = true;
    wait_queue_wake_all(&sta.wake);
    spin_unlock_irqrestore(&sta.lock, flags);
}

/* Once a minute: how often the thread woke (the battery's view of it). */
static void count_wakeup(uint64_t now)
{
    sta.wakeups++;
    if (sta.wakeups_since_ms == 0)
        sta.wakeups_since_ms = now;
    uint64_t span = now - sta.wakeups_since_ms;
    if (span < WAKEUPS_LOG_MS)
        return;
    /* The storm guard's margin (K1330): the most empty interrupt rounds
     * the driver counted in a second in this minute, then cleared. */
    uint32_t peak = sta.hw != NULL ? __atomic_exchange_n(&sta.hw->empty_rounds_peak, 0,
                                                         __ATOMIC_RELAXED) : 0;
    wifi_trace("wifi thread: %lu wake-ups in %lu s (%lu a second), driver interrupts %s, "
               "at most %u empty interrupt rounds in a second",
               (unsigned long)sta.wakeups, (unsigned long)(span / 1000),
               (unsigned long)(sta.wakeups * 1000 / span),
               sta.hw != NULL && sta.hw->interrupts ? "on" : "off", peak);
    sta.wakeups = 0;
    sta.wakeups_since_ms = now;
}

void wifi_hw_status(struct wifi_hw *hw, bool problem, bool firmware_missing,
                    const char *format, ...)
{
    if (hw != sta.hw)
        return;                         /* (a driver's tests: no station) */
    va_list args;
    va_start(args, format);
    kvsnprintf(sta.device_message, sizeof sta.device_message, format, args);
    va_end(args);
    sta.device_problem = problem;
    sta.firmware_missing = firmware_missing;
    publish();
}

/* ------------------------------------------------------------ the netdev -- */

static int wlan_transmit(struct netdev *dev, const void *frame, size_t length)
{
    (void)dev;
    if (!__atomic_load_n(&sta.link_wanted, __ATOMIC_ACQUIRE))
        return -ENETDOWN;
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    bool ok = ring_put(&sta.to_air, frame, length, 0, 0);
    sta.kicked = true;
    wait_queue_wake_all(&sta.wake);
    spin_unlock_irqrestore(&sta.lock, flags);
    return ok ? 0 : -EAGAIN;
}

static void wlan_poll(struct netdev *dev)
{
    static uint8_t frame[ETH_FRAME_MAX];
    netdev_set_link(dev, __atomic_load_n(&sta.link_wanted, __ATOMIC_ACQUIRE), LINK_MBPS, false);
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&sta.lock);
        size_t length = ring_get(&sta.to_stack, frame, NULL, NULL);
        spin_unlock_irqrestore(&sta.lock, flags);
        if (length == 0)
            break;
        netdev_receive(dev, frame, length);
    }
}

static const struct netdev_ops wlan_ops = { .transmit = wlan_transmit, .poll = wlan_poll };

/* ------------------------------------------------------------ the thread -- */

/* Switch the radio off: leave the network, stop the card. */
static void radio_off(const char *why)
{
    leave(WLAN_REASON_DEAUTH_LEAVING, true);
    if (sta.scanning)
        sta.hw->ops->scan_abort(sta.hw);
    sta.scanning = false;
    sta.want_connected = false;
    sta.hw->ops->stop(sta.hw);
    sta.radio_on = false;
    wifi_log(KLOG_INFO, "radio switched off%s", why);
    publish();
}

/* The switch was left off (the file says so, or it was switched off
 * before the card was there): off again, before anything is joined. */
static void apply_saved_radio(void)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    bool off = sta.saved_loaded && sta.radio_off_saved;
    bool held = sta.held_off;
    spin_unlock_irqrestore(&sta.lock, flags);
    if (off && sta.device_ok && sta.radio_on)
        radio_off(" (it was left off)");
    else if (held && sta.device_ok && sta.radio_on)
        radio_off(" (the network is off)");
}

/* ----------------------------------------- K1194, the radio switch -- */

#define SWITCH_LOOK_MS  250             /* asked this often while off      */

void wifi_hw_radio_switch(struct wifi_hw *hw, bool off)
{
    if (hw != sta.hw)
        return;                         /* (a driver's tests: no station) */
    sta.switch_seen = true;
    sta.switch_off = off;
    if (off)
        sta.switch_was_off = true;
}

/* Is the radio wanted on: not left off (the saved switch, K151), not
 * held off by the network-off switch? */
static bool radio_wanted(void)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    bool wanted = !sta.radio_off_saved && !sta.held_off;
    spin_unlock_irqrestore(&sta.lock, flags);
    return wanted;
}

/*
 * The switch went off: the radio can't send or hear any more. Leave the
 * network without a deauthentication (it could not go out), stop the
 * scan and the device, take the link down. The network wanted stays
 * wanted - joined again at once when the switch comes back on (not one
 * of the five tries of a lost connection: nothing failed). The saved
 * switch is not changed: this is the hardware's, not the person's.
 */
static void radio_switched_off(void)
{
    struct wifi_hw *hw = sta.hw;
    __atomic_store_n(&sta.rfkill, true, __ATOMIC_RELEASE);
    sta.next_switch_look = timer_uptime_ms() + SWITCH_LOOK_MS;
    wifi_log(KLOG_WARN, "the radio is switched off by the Wi-Fi key or switch: nothing is "
             "scanned or joined until it is switched on");
    if (sta.device_ok && sta.radio_on) {
        bool was = sta.state != ST_IDLE;
        leave(WLAN_REASON_DEAUTH_LEAVING, false);
        if (sta.scanning)
            hw->ops->scan_abort(hw);
        sta.scanning = sta.scan_for_search = sta.scan_for_auto = false;
        hw->ops->stop(hw);
        sta.radio_on = false;
        if (was || sta.want_connected) {
            sta.reconnect_at = 0;
            sta.reconnects = 0;
        }
    }
    /* A start the switch refused is no device problem, whichever path
     * tried it (attach, the radio switched on, a firmware restart): the
     * driver's own "can't start" status is dropped here, once (the fresh
     * review of K1194, F4) - else it showed as UNAVAILABLE after the
     * switch came on with the radio left off. */
    sta.device_problem = false;
    sta.firmware_missing = false;
    sta.device_message[0] = '\0';
    sta.failed = false;
    set_link(false);
    publish();
}

static void start_device(void);

/* The switch came back on: start the device again if the radio is
 * wanted on (else it stays off, as the person left it). */
static void radio_switched_on(void)
{
    struct wifi_hw *hw = sta.hw;
    __atomic_store_n(&sta.rfkill, false, __ATOMIC_RELEASE);
    wifi_log(KLOG_INFO, "the radio switch is on again");
    if (!sta.device_ok) {
        /* Never started: it was off then. Started now only if the radio
         * is wanted on; else when it is switched on (F7). */
        if (radio_wanted()) {
            start_device();
        } else {
            __atomic_store_n(&sta.start_deferred, true, __ATOMIC_RELEASE);
            wifi_log(KLOG_INFO, "Wi-Fi stays off, as chosen; the card starts when it is "
                     "switched on");
            publish();
        }
        return;
    }
    if (!sta.radio_on && radio_wanted()) {
        int err = hw->ops->start(hw);
        if (sta.switch_seen && sta.switch_off) {
            sta.switch_seen = sta.switch_was_off = false;    /* off again already */
            radio_switched_off();
            return;
        }
        if (err < 0) {
            sta.device_ok = false;
            sta.device_problem = true;
            wifi_log(KLOG_FAIL, "the radio did not come back on (%s)", error_name(err));
        } else {
            /* (auto_paused as it was: a Disconnect asked before or while
             * the switch was off still holds.) */
            sta.radio_on = true;
            sta.next_auto_scan = timer_uptime_ms() + 200;
        }
    }
    publish();
}

/* What the driver said about the switch (or, while it is off, what it
 * says when asked), acted on. On the thread, outside any op. */
static void handle_radio_switch(void)
{
    struct wifi_hw *hw = sta.hw;
    if (hw == NULL || hw == sta.hw_detaching)
        return;
    uint64_t now = timer_uptime_ms();
    if (sta.rfkill && !sta.switch_seen && hw->ops->radio_switch_off != NULL &&
        now >= sta.next_switch_look) {
        sta.next_switch_look = now + SWITCH_LOOK_MS;
        if (!hw->ops->radio_switch_off(hw)) {
            sta.switch_seen = true;
            sta.switch_off = false;
        }
    }
    if (!sta.switch_seen)
        return;
    bool was_off = sta.switch_was_off;
    sta.switch_seen = sta.switch_was_off = false;
    if (was_off && !sta.rfkill)
        radio_switched_off();
    if (!sta.switch_off && sta.rfkill)
        radio_switched_on();
}

static void start_device(void)
{
    struct wifi_hw *hw = sta.hw;
    sta.device_ok = false;
    sta.starting = true;
    sta.device_problem = false;
    __atomic_store_n(&sta.start_deferred, false, __ATOMIC_RELEASE);
    publish();
    wifi_log(KLOG_INFO, "starting %s (%s at %s)", hw->name, hw->driver, hw->location);
    int err = hw->ops->start(hw);
    sta.starting = false;
    if (err < 0 && sta.switch_seen && sta.switch_off) {
        /* K1194: refused because the radio is switched off - no device
         * problem; started when the switch comes on. */
        sta.switch_seen = sta.switch_was_off = false;
        radio_switched_off();
        return;
    }
    if (err < 0) {
        if (!sta.device_problem) {
            sta.device_problem = true;
            ksnprintf(sta.device_message, sizeof sta.device_message, "%s failed to start (%s)",
                      hw->name, error_name(err));
        }
        wifi_log(KLOG_FAIL, "%s is not usable: %s. The rest of the system is not affected.",
                 hw->name, sta.device_message);
        /* The driver took the card (netdev) but can't run it. */
        enum driver_id id = driver_named(hw->driver);
        if (id != DRIVER_COUNT && !sta.driver_failed) {
            sta.driver_failed = true;
            driver_detach(id, hw->location);
            driver_fail(id, hw->location, sta.device_message);
        }
        publish();
        return;
    }
    sta.device_ok = true;
    sta.radio_on = true;
    if (sta.driver_failed) {                    /* it runs again */
        sta.driver_failed = false;
        enum driver_id id = driver_named(hw->driver);
        if (id != DRIVER_COUNT)
            driver_attach(id, hw->location);
    }
    sta.device_message[0] = '\0';
    wifi_log(KLOG_OK, "%s is ready (MAC " MAC_FMT ")", hw->name, MAC_ARGS(hw->mac));
    memcpy(sta.dev.mac, hw->mac, 6);
    sta.auto_paused = false;
    sta.next_auto_scan = timer_uptime_ms() + 500;
    if (sta.next_store_try < timer_uptime_ms() + 1000)
        sta.next_store_try = timer_uptime_ms() + 1000;
    publish();
    apply_saved_radio();                /* a card that came after the file */
}

static void handle_requests(void)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    unsigned r = sta.requests;
    sta.requests = 0;
    bool have_connect = r & REQ_CONNECT;
    uint8_t ssid[NET_WIFI_SSID_MAX];
    size_t ssid_len = 0;
    uint8_t pmk[WPA_PMK_LEN];
    bool has_pmk = false, save = false;
    if (have_connect) {
        memcpy(ssid, sta.req.ssid, sizeof ssid);
        ssid_len = sta.req.ssid_len;
        memcpy(pmk, sta.req.pmk, sizeof pmk);
        has_pmk = sta.req.has_pmk;
        save = sta.req.save;
        secure_zero(sta.req.pmk, sizeof sta.req.pmk);
    }
    spin_unlock_irqrestore(&sta.lock, flags);

    if (r & REQ_POWER_SAVE && sta.hw != NULL && sta.device_ok) {
        apply_power_save();
        publish();                      /* the setting is in the status too */
    }
    if (r & REQ_TEST_PN) {
        flags = spin_lock_irqsave(&sta.lock);
        uint64_t pn = sta.test_tx_pn;
        spin_unlock_irqrestore(&sta.lock, flags);
        if (sta.ptk_installed)
            sta.tx_pn = pn;
    }
    if (r & REQ_START)
        start_device();
    /* Switched on with the card never started, the switch on (F7). */
    if (r & REQ_RADIO_ON && !sta.device_ok && !sta.rfkill &&
        __atomic_load_n(&sta.start_deferred, __ATOMIC_ACQUIRE) && radio_wanted())
        start_device();
    if (!sta.device_ok) {
        secure_zero(pmk, sizeof pmk);
        return;
    }
    flags = spin_lock_irqsave(&sta.lock);
    bool held = sta.held_off;
    spin_unlock_irqrestore(&sta.lock, flags);
    if (r & REQ_RADIO_OFF && sta.radio_on)
        radio_off(held ? " (the network is off)" : "");
    /* Switched off by the hardware switch (K1194): the wish is kept (the
     * saved switch) and followed when the switch comes on. */
    if (r & REQ_RADIO_ON && !sta.radio_on && !held && !sta.rfkill) {
        wifi_log(KLOG_INFO, "radio switching on");
        int err = sta.hw->ops->start(sta.hw);
        if (err < 0 && sta.switch_seen && sta.switch_off) {
            /* Refused: the hardware switch is off (K1194) - no device
             * problem; it comes on with the switch. */
            sta.switch_seen = sta.switch_was_off = false;
            radio_switched_off();
        } else if (err < 0) {
            sta.device_ok = false;
            sta.device_problem = true;
            wifi_log(KLOG_FAIL, "the radio did not come back on (%s)", error_name(err));
        } else {
            sta.radio_on = true;
            sta.auto_paused = false;
            sta.next_auto_scan = timer_uptime_ms() + 200;
        }
        publish();
    }
    if (r & REQ_DISCONNECT && sta.rfkill) {
        /* Off by the switch (K1194), the network it was on still wanted:
         * not any more - nothing is joined when the switch comes on. */
        sta.want_connected = false;
        sta.auto_paused = true;
        sta.scan_for_auto = false;
        sta.failed = false;
        publish();
    }
    if (!sta.radio_on) {
        secure_zero(pmk, sizeof pmk);
        return;
    }
    if (r & REQ_DISCONNECT) {
        sta.want_connected = false;
        sta.auto_paused = true;
        sta.scan_for_auto = false;
        sta.failed = false;
        if (sta.state != ST_IDLE) {
            wifi_log(KLOG_INFO, "disconnecting from %s (asked to)", target_name());
            leave(WLAN_REASON_DEAUTH_LEAVING, sta.state >= ST_ASSOC);
        }
        sta.scan_for_search = false;
        publish();
    }
    if (have_connect) {
        if (sta.state != ST_IDLE)
            leave(WLAN_REASON_DEAUTH_LEAVING, sta.state >= ST_ASSOC);
        memcpy(sta.target_ssid, ssid, ssid_len);
        sta.target_ssid_len = ssid_len;
        memcpy(sta.pmk, pmk, sizeof pmk);
        sta.has_pmk = has_pmk;
        sta.save_on_success = save;
        sta.want_connected = true;
        sta.auto_paused = false;
        sta.was_connected = false;
        sta.reconnects = 0;
        sta.scan_for_auto = false;
        strikes_clear();                        /* K1065: perhaps a new password */
        /* A new request has failed in nothing yet: the status must not
         * go on saying the last attempt's reason (a wrong password, say)
         * while this one runs (fresh review of K1065: found when a test
         * after a wrong-password test read the old reason). */
        sta.fail_reason = NET_WIFI_FAIL_NONE;
        wifi_log(KLOG_INFO, "connecting to %s (asked to%s)", target_name(),
                 has_pmk ? ", with a key" : "");
        begin_connect();
    }
    secure_zero(pmk, sizeof pmk);
    if (r & REQ_SCAN)
        start_scan(NULL, 0);
}

/* How long the round took (K170): kept for the tests, said in the log
 * when it is long enough to matter to the card (its RX ring of 256
 * buffers lasts some 50 ms at full speed). */
static void round_done(uint64_t start_ns, uint64_t start_cpu_ns, unsigned rx, unsigned tx)
{
    uint64_t ns = timer_uptime_ns() - start_ns;
    uint64_t crypto_ns = sta.round_crypto_ns;
    sta.round_crypto_ns = 0;
    if (rx + tx > 0) {
        struct wifi_test_round r = {
            .ns = ns, .cpu_ns = thread_cpu_time_ns(thread_current()) - start_cpu_ns,
            .crypto_ns = crypto_ns, .rx = (uint16_t)rx, .tx = (uint16_t)tx,
        };
        uint64_t flags = spin_lock_irqsave(&sta.lock);
        sta.rounds[(sta.round_head + sta.round_count) % WIFI_TEST_ROUNDS] = r;
        if (sta.round_count < WIFI_TEST_ROUNDS)
            sta.round_count++;
        else
            sta.round_head = (sta.round_head + 1) % WIFI_TEST_ROUNDS;
        spin_unlock_irqrestore(&sta.lock, flags);
    }
    if (ns > __atomic_load_n(&sta.round_max_ns, __ATOMIC_RELAXED))
        __atomic_store_n(&sta.round_max_ns, ns, __ATOMIC_RELAXED);
    uint64_t now = timer_uptime_ms();
    if (ns >= (uint64_t)ROUND_SLOW_MS * 1000000 && now - sta.round_slow_logged_ms >= 10000) {
        sta.round_slow_logged_ms = now;
        wifi_log(KLOG_WARN, "one round of the Wi-Fi thread took %lu ms (%u frames in, %u out; "
                 "%lu ms of it CCMP)", ns / 1000000, rx, tx, crypto_ns / 1000000);
    }
}

static void handle_timers(uint64_t now)
{
    if (sta.scanning && now >= sta.scan_deadline) {
        wifi_log(KLOG_WARN, "the scan did not finish in %u s: stopping it", SCAN_TIMEOUT_MS / 1000);
        sta.hw->ops->scan_abort(sta.hw);
        scan_finished(true);
    }
    /* The driver lost the network while we were still joining it (its
     * firmware restarted): start over now rather than wait for a time
     * limit - in the handshake that would even read as a wrong password. */
    if (lost_flag && sta.state >= ST_AUTH && sta.state < ST_CONNECTED) {
        lost_flag = false;
        fail(NET_WIFI_FAIL_LOST, 0, "Lost %s while connecting", target_name());
    }
    switch (sta.state) {
    case ST_AUTH:
    case ST_ASSOC:
        if (now < sta.deadline)
            break;
        if (sta.tries >= MGMT_TRIES) {
            fail(NET_WIFI_FAIL_TIMEOUT, 0, "%s did not answer (%s)", target_name(),
                 sta.state == ST_AUTH ? "authentication" : "association");
            break;
        }
        sta.tries++;
        if (sta.state == ST_AUTH) {
            sta.deadline = now + AUTH_TIMEOUT_MS;
            send_auth();
        } else {
            sta.deadline = now + ASSOC_TIMEOUT_MS;
            send_assoc();
        }
        break;
    case ST_HANDSHAKE:
        if (now < sta.deadline)
            break;
        if (netk_answered())
            handshake_failed(0);                /* K1065: the AP's silence */
        else if (sta.msg2_sent)
            fail(NET_WIFI_FAIL_TIMEOUT, WLAN_REASON_4WAY_TIMEOUT,
                 "The key handshake with %s was cut short: netk ended", target_name());
        else if (!net_service_attached())
            fail(NET_WIFI_FAIL_TIMEOUT, WLAN_REASON_4WAY_TIMEOUT,
                 "No key handshake with %s: the network service (netk) is not running",
                 target_name());
        else
            fail(NET_WIFI_FAIL_TIMEOUT, WLAN_REASON_4WAY_TIMEOUT,
                 "%s did not start the key handshake", target_name());
        break;
    case ST_CONNECTED:
        if (lost_flag || (sta.hw->reports_beacons && now - sta.last_beacon_ms > BEACON_LOSS_MS)) {
            lost_flag = false;
            fail(NET_WIFI_FAIL_LOST, WLAN_REASON_INACTIVITY, "Lost the connection to %s",
                 target_name());
        }
        break;
    case ST_IDLE:
        if (sta.want_connected && now >= sta.reconnect_at) {
            wifi_log(KLOG_INFO, "trying %s again", target_name());
            begin_connect();
        } else if (!sta.want_connected && !sta.auto_paused && now >= sta.next_auto_scan &&
                   !sta.scanning) {
            sta.next_auto_scan = now + AUTO_SCAN_MS;
            uint64_t flags = spin_lock_irqsave(&sta.lock);
            size_t saved = 0;
            for (size_t i = 0; i < sta.saved_count; i++)
                saved += !sta.saved[i].no_auto;
            spin_unlock_irqrestore(&sta.lock, flags);
            if (saved > 0) {
                sta.scan_for_auto = true;
                start_scan(NULL, 0);
            }
        }
        break;
    default:
        break;
    }
    lost_flag = false;
}

/* The saved networks and the radio switch: read once /home is there;
 * written when changed. Radio on or off: the switch is written either way. */
static void handle_store(uint64_t now)
{
    if (now >= sta.next_store_try && vfs_mounted_at("/") != NULL) {
        sta.next_store_try = now + STORE_RETRY_MS;
        uint64_t flags = spin_lock_irqsave(&sta.lock);
        bool loaded = sta.saved_loaded, dirty = sta.saved_dirty;
        spin_unlock_irqrestore(&sta.lock, flags);
        if (!loaded) {
            store_load();
            flags = spin_lock_irqsave(&sta.lock);
            bool now_loaded = sta.saved_loaded;
            spin_unlock_irqrestore(&sta.lock, flags);
            if (now_loaded) {
                apply_saved_radio();        /* left off: no joining at all */
                sta.next_auto_scan = now;   /* look for them right away */
            }
            loaded = now_loaded;
        }
        if (loaded && dirty)
            store_save();
    }
}

static int wifi_thread(void *unused)
{
    (void)unused;
    static uint8_t frame[RX_SLOT_SIZE];
    bool more = false;          /* frames left over from the last round */
    for (;;) {
        /* A device going away (tests). */
        uint64_t flags = spin_lock_irqsave(&sta.lock);
        struct wifi_hw *detaching = sta.hw_detaching;
        spin_unlock_irqrestore(&sta.lock, flags);
        if (detaching != NULL) {
            if (sta.device_ok && sta.radio_on) {
                leave(WLAN_REASON_DEAUTH_LEAVING, sta.state >= ST_ASSOC);
                if (sta.scanning)
                    detaching->ops->scan_abort(detaching);
                detaching->ops->stop(detaching);
            }
            sta.scanning = sta.device_ok = sta.radio_on = false;
            __atomic_store_n(&sta.rfkill, false, __ATOMIC_RELEASE);
            __atomic_store_n(&sta.start_deferred, false, __ATOMIC_RELEASE);
            sta.switch_seen = sta.switch_was_off = false;
            sta.want_connected = false;
            sta.state = ST_IDLE;
            forget_keys();          /* and the handshake, for netk */
            sta.ps_active = false;
            sta.failed = false;
            set_link(false);
            flags = spin_lock_irqsave(&sta.lock);
            sta.hw = NULL;
            sta.hw_detaching = NULL;
            sta.bss_count = 0;
            sta.strikes = 0;            /* K1065: nothing known about any AP */
            sta.skip_until = 0;
            ring_clear(&sta.rx);
            spin_unlock_irqrestore(&sta.lock, flags);
            publish();
            continue;
        }

        handle_requests();
        handle_radio_switch();
        handle_service();
        if (sta.renew_keys)                 /* (netk's frames use the key too) */
            renew_keys();
        if (sta.hw != NULL && sta.device_ok && sta.radio_on) {
            /* At most FRAMES_PER_ROUND frames each way, then round again
             * at once (K170): the driver's poll - which gives the card
             * back its RX buffers and reads command answers, beacon
             * reports, TX status - comes between, never after a whole
             * ring of CCMP work (64 frames: 85 ms on a processor without
             * AES-NI, more than the card's 256 buffers last). */
            uint64_t round_start = timer_uptime_ns();
            uint64_t round_cpu = thread_cpu_time_ns(thread_current());
            unsigned round_rx = 0, round_tx = 0;
            sta.hw->ops->poll(sta.hw);
            if (sta.switch_seen && sta.switch_was_off) {
                /* The poll said the switch went off: act before this round
                 * sends anything (a command or frame now is refused, and
                 * would be taken for a device failure; the fresh review of
                 * K1194, F5). The frames waiting are dropped (leave). */
                handle_radio_switch();
                if (!sta.radio_on) {
                    more = false;
                    continue;
                }
            }
            while (round_rx < FRAMES_PER_ROUND) {
                int signal;
                unsigned channel;
                flags = spin_lock_irqsave(&sta.lock);
                size_t length = ring_get(&sta.rx, frame, &signal, &channel);
                spin_unlock_irqrestore(&sta.lock, flags);
                if (length == 0)
                    break;
                handle_frame(frame, length, signal, channel);
                round_rx++;
            }
            if (scan_done_flag) {
                scan_done_flag = false;
                if (sta.scanning)
                    scan_finished(scan_aborted_flag);
            }
            /* Ethernet frames from the stack. */
            while (round_tx < FRAMES_PER_ROUND) {
                flags = spin_lock_irqsave(&sta.lock);
                size_t length = ring_get(&sta.to_air, frame, NULL, NULL);
                spin_unlock_irqrestore(&sta.lock, flags);
                if (length == 0)
                    break;
                if (sta.state != ST_CONNECTED || length < ETH_HEADER ||
                    memcmp(frame + 6, sta.hw->mac, 6) != 0) {
                    __atomic_fetch_add(&sta.dev.tx_dropped, 1, __ATOMIC_RELAXED);
                    continue;
                }
                send_data(frame, (uint16_t)(frame[12] << 8 | frame[13]), frame + ETH_HEADER,
                          length - ETH_HEADER);
                round_tx++;
            }
            if (sta.renew_keys)
                renew_keys();
            handle_timers(timer_uptime_ms());
            round_done(round_start, round_cpu, round_rx, round_tx);
            more = round_rx == FRAMES_PER_ROUND || round_tx == FRAMES_PER_ROUND;
            handle_radio_switch();          /* said from inside the poll */
        }

        uint64_t now = timer_uptime_ms();
        /* The file is read (and the person's choices saved) while the card
         * is off by the switch too: what it says decides whether the card
         * starts when the switch comes on (F7). */
        if (sta.hw != NULL && (sta.device_ok || sta.rfkill ||
                               __atomic_load_n(&sta.start_deferred, __ATOMIC_ACQUIRE)))
            handle_store(now);
        uint32_t interval = POLL_IDLE_MS;
        if (sta.hw != NULL && sta.device_ok && sta.radio_on) {
            count_wakeup(now);
            if (sta.hw->interrupts) {
                /* The card says when something arrives: only the timers. */
                interval = sta.state != ST_IDLE && sta.state != ST_CONNECTED
                         ? POLL_IRQ_BUSY_MS : POLL_IRQ_SAFETY_MS;
            } else if (sta.state != ST_IDLE && sta.state != ST_CONNECTED) {
                interval = POLL_BUSY_MS;
            } else if (sta.state == ST_CONNECTED) {
                interval = now - sta.last_traffic_ms < 1000 ? POLL_BUSY_MS : POLL_CONNECTED_MS;
            } else if (sta.scanning) {
                interval = POLL_CONNECTED_MS;
            }
        }
        if (more) {
            /* Frames left: the next round now, after letting others run. */
            more = false;
            thread_yield();
            continue;
        }
        flags = spin_lock_irqsave(&sta.lock);
        if (!sta.kicked && sta.requests == 0)
            wait_queue_wait(&sta.wake, &sta.lock, timer_deadline_ms(interval));
        sta.kicked = false;
        spin_unlock_irqrestore(&sta.lock, flags);
    }
    return 0;
}

/* ------------------------------------------------------ attach / detach -- */

/* One attach at a time: the boot starts network adapters side by side
 * (drivers/net/netdev.h), and the check that no device is attached and
 * the first attach's set-up (the rings, wlan0, the thread) must be one
 * step - two radios starting at once would otherwise both pass it. */
static struct mutex attach_lock = MUTEX_INIT(attach_lock, "wifi attach");

static int attach_locked(struct wifi_hw *hw);

int wifi_attach(struct wifi_hw *hw)
{
    mutex_lock(&attach_lock);
    int result = attach_locked(hw);
    mutex_unlock(&attach_lock);
    return result;
}

static int attach_locked(struct wifi_hw *hw)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    bool busy = sta.hw != NULL || sta.hw_detaching != NULL;
    spin_unlock_irqrestore(&sta.lock, flags);
    if (busy)
        return -EBUSY;
    if (!sta.created) {
        if (!ring_init(&sta.rx, RX_SLOTS, RX_SLOT_SIZE) ||
            !ring_init(&sta.to_air, ETH_SLOTS, ETH_FRAME_MAX) ||
            !ring_init(&sta.to_stack, ETH_SLOTS, ETH_FRAME_MAX))
            return -ENOMEM;
        struct netdev *dev = &sta.dev;
        strlcpy(dev->name, hw->name, sizeof dev->name);
        strlcpy(dev->driver, hw->driver, sizeof dev->driver);
        strlcpy(dev->location, hw->location, sizeof dev->location);
        memcpy(dev->mac, hw->mac, 6);
        dev->ops = &wlan_ops;
        dev->wireless = true;
        dev->has_irq = false;
        /* No interrupt of its own, but nothing arrives unannounced: the
         * wifi thread kicks the net thread for every frame it queues for
         * the stack and every link change (handle_data, set_link). So it
         * is never polled on a timer (netdev.c, THE NET THREAD'S SLEEP;
         * G7: 91 wake-ups a second on an idle Legion before). */
        dev->event_driven = true;
        int err = netdev_register(dev);
        if (err < 0)
            return err;
        struct thread *t = thread_create("wifi", wifi_thread, NULL);
        if (t == NULL)
            return -ENOMEM;
        thread_detach(t);
        sta.created = true;
    } else {
        strlcpy(sta.dev.name, hw->name, sizeof sta.dev.name);
        strlcpy(sta.dev.driver, hw->driver, sizeof sta.dev.driver);
        strlcpy(sta.dev.location, hw->location, sizeof sta.dev.location);
        memcpy(sta.dev.mac, hw->mac, 6);
    }
    hw->sta = NULL;
    flags = spin_lock_irqsave(&sta.lock);
    sta.hw = hw;
    sta.device_ok = false;
    sta.starting = true;
    sta.device_problem = false;
    sta.firmware_missing = false;
    sta.device_message[0] = '\0';
    spin_unlock_irqrestore(&sta.lock, flags);
    request(REQ_START);
    return 0;
}

void wifi_detach(struct wifi_hw *hw)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    if (sta.hw == hw)
        sta.hw_detaching = hw;
    sta.kicked = true;
    wait_queue_wake_all(&sta.wake);
    spin_unlock_irqrestore(&sta.lock, flags);
    /* Wait for the thread to let go (it never touches hw afterwards). */
    for (int i = 0; i < 500; i++) {
        flags = spin_lock_irqsave(&sta.lock);
        bool gone = sta.hw != hw;
        spin_unlock_irqrestore(&sta.lock, flags);
        if (gone)
            return;
        thread_sleep_ms(10);
    }
    wifi_log(KLOG_WARN, "the wifi thread did not release %s in time", hw->name);
}

/* ------------------------------------------------------- the public side -- */

bool wifi_present(void)
{
    return __atomic_load_n(&sta.hw, __ATOMIC_ACQUIRE) != NULL;
}

int wifi_netdev_index(void)
{
    return sta.created ? (int)sta.dev.index : -1;
}

void wifi_get_status(struct net_wifi_status *out)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    *out = sta.status;
    out->results = (uint32_t)sta.bss_count;
    bool created = sta.created;
    spin_unlock_irqrestore(&sta.lock, flags);
    if (out->generation == 0) {
        out->generation = 1;
        out->adapter = created ? sta.dev.index : NET_NONE;
        if (!wifi_present())
            strlcpy(out->message, "No Wi-Fi adapter", sizeof out->message);
    }
    if (out->state == NET_WIFI_CONNECTED && created && sta.dev.ip.address != 0)
        out->flags |= NET_WIFI_FLAG_ONLINE;
}

bool wifi_connected_name(uint8_t ssid[NET_WIFI_SSID_MAX], uint8_t *length)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    bool connected = sta.status.state == NET_WIFI_CONNECTED && sta.status.ssid_len > 0 &&
                     sta.status.ssid_len <= NET_WIFI_SSID_MAX;
    if (connected) {
        memcpy(ssid, sta.status.ssid, sta.status.ssid_len);
        *length = sta.status.ssid_len;
    }
    spin_unlock_irqrestore(&sta.lock, flags);
    return connected;
}

static bool usable(void)
{
    return wifi_present() && sta.device_ok;
}

/* Off, but not by a failure: the switch (K1194), or left off by the
 * person with the card not started yet (F7). */
static bool radio_down_not_failed(void)
{
    return wifi_present() && (__atomic_load_n(&sta.rfkill, __ATOMIC_ACQUIRE) ||
                              __atomic_load_n(&sta.start_deferred, __ATOMIC_ACQUIRE));
}

int wifi_scan(void)
{
    if (radio_down_not_failed())
        return -ENETDOWN;               /* K1194: the radio switch is off */
    if (!usable() || sta.device_problem)
        return -ENODEV;
    if (!sta.radio_on)
        return -ENETDOWN;
    if (sta.state == ST_AUTH || sta.state == ST_ASSOC || sta.state == ST_HANDSHAKE)
        return -EBUSY;
    request(REQ_SCAN);
    return 0;
}

size_t wifi_results(struct net_wifi_bss *out, size_t max)
{
    uint64_t now = timer_uptime_ms();
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    size_t total = 0;
    struct net_wifi_status status = sta.status;
    /* Strongest first: a selection sort over what is fresh. */
    bool taken[NET_WIFI_RESULTS_MAX] = { false };
    for (size_t i = 0; i < sta.bss_count; i++)
        if (now - sta.bss[i].seen_ms <= BSS_EXPIRE_MS)
            total++;
    for (size_t n = 0; n < max && n < total; n++) {
        size_t best = SIZE_MAX;
        for (size_t i = 0; i < sta.bss_count; i++)
            if (!taken[i] && now - sta.bss[i].seen_ms <= BSS_EXPIRE_MS &&
                (best == SIZE_MAX || sta.bss[i].signal_dbm > sta.bss[best].signal_dbm))
                best = i;
        if (best == SIZE_MAX)
            break;
        taken[best] = true;
        const struct wifi_bss *b = &sta.bss[best];
        struct net_wifi_bss *o = &out[n];
        memset(o, 0, sizeof *o);
        memcpy(o->bssid, b->bssid, 6);
        o->ssid_len = b->ssid_len;
        memcpy(o->ssid, b->ssid, b->ssid_len);
        o->signal_dbm = b->signal_dbm;
        o->channel = b->channel;
        o->security = b->security;
        o->frequency_mhz = wlan_channel_mhz(b->channel);
        o->age_ms = (uint32_t)(now - b->seen_ms);
        o->flags = (b->supported ? NET_WIFI_BSS_SUPPORTED : 0) |
                   (saved_find(b->ssid, b->ssid_len) ? NET_WIFI_BSS_SAVED : 0);
        if (status.state >= NET_WIFI_CONNECTING && memcmp(status.bssid, b->bssid, 6) == 0)
            o->flags |= NET_WIFI_BSS_CURRENT;
    }
    spin_unlock_irqrestore(&sta.lock, flags);
    return total;
}

int wifi_connect(const uint8_t *ssid, size_t ssid_len, const char *passphrase, bool save)
{
    if (ssid_len == 0 || ssid_len > NET_WIFI_SSID_MAX)
        return -EINVAL;
    if (radio_down_not_failed())
        return -ENETDOWN;               /* K1194: the radio switch is off */
    if (!usable())
        return -ENODEV;
    if (!sta.radio_on)
        return -ENETDOWN;
    uint8_t pmk[WPA_PMK_LEN];
    bool has_pmk = false;
    if (passphrase != NULL && passphrase[0] != '\0') {
        /* PBKDF2, 4096 rounds: a fraction of a second, on the caller. */
        if (!wpa_passphrase_to_pmk(passphrase, ssid, ssid_len, pmk))
            return -EINVAL;
        has_pmk = true;
    }
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    if (!has_pmk) {
        struct saved_network *s = saved_find(ssid, ssid_len);
        if (s != NULL && !s->open) {
            memcpy(pmk, s->pmk, WPA_PMK_LEN);
            has_pmk = true;
        }
    }
    memcpy(sta.req.ssid, ssid, ssid_len);
    sta.req.ssid_len = ssid_len;
    memcpy(sta.req.pmk, pmk, WPA_PMK_LEN);
    sta.req.has_pmk = has_pmk;
    sta.req.save = save;
    sta.requests |= REQ_CONNECT;
    sta.requests &= ~REQ_DISCONNECT;
    sta.kicked = true;
    wait_queue_wake_all(&sta.wake);
    spin_unlock_irqrestore(&sta.lock, flags);
    secure_zero(pmk, sizeof pmk);
    return 0;
}

int wifi_disconnect(void)
{
    if (!usable())
        return -ENODEV;
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    sta.requests &= ~REQ_CONNECT;
    secure_zero(sta.req.pmk, sizeof sta.req.pmk);
    sta.requests |= REQ_DISCONNECT;
    sta.kicked = true;
    wait_queue_wake_all(&sta.wake);
    spin_unlock_irqrestore(&sta.lock, flags);
    return 0;
}

int wifi_forget(const uint8_t *ssid, size_t ssid_len)
{
    if (ssid_len == 0 || ssid_len > NET_WIFI_SSID_MAX)
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    struct saved_network *s = saved_find(ssid, ssid_len);
    int err = -ENOENT;
    if (s != NULL) {
        secure_zero(s, sizeof *s);
        *s = sta.saved[--sta.saved_count];
        secure_zero(&sta.saved[sta.saved_count], sizeof sta.saved[0]);
        sta.saved_dirty = true;
        sta.requests |= REQ_STORE;
        sta.kicked = true;
        wait_queue_wake_all(&sta.wake);
        err = 0;
    }
    spin_unlock_irqrestore(&sta.lock, flags);
    if (err == 0) {
        sta.next_store_try = 0;
        char name[NET_WIFI_SSID_MAX + 1];
        ssid_text(ssid, ssid_len, name, sizeof name);
        wifi_log(KLOG_INFO, "saved network %s forgotten", name);
    }
    return err;
}

size_t wifi_known(struct net_wifi_known *out, size_t max)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    size_t total = sta.saved_count;
    for (size_t i = 0; i < total && i < max; i++) {
        memset(&out[i], 0, sizeof out[i]);
        memcpy(out[i].ssid, sta.saved[i].ssid, sta.saved[i].ssid_len);
        out[i].ssid_len = sta.saved[i].ssid_len;
        out[i].flags = (sta.saved[i].open ? NET_WIFI_KNOWN_OPEN : 0) |
                       (sta.saved[i].no_auto ? NET_WIFI_KNOWN_NO_AUTO : 0) |
                       (uint32_t)sta.saved[i].priority << NET_WIFI_KNOWN_PRIORITY_SHIFT;
    }
    spin_unlock_irqrestore(&sta.lock, flags);
    return total;
}

int wifi_known_set(const uint8_t *ssid, size_t ssid_len, uint32_t flags)
{
    if (ssid_len == 0 || ssid_len > NET_WIFI_SSID_MAX || (flags & ~NET_WIFI_KNOWN_FLAGS) != 0)
        return -EINVAL;
    uint64_t irq = spin_lock_irqsave(&sta.lock);
    struct saved_network *s = saved_find(ssid, ssid_len);
    int err = -ENOENT;
    bool changed = false;
    if (s != NULL) {
        bool no_auto = (flags & NET_WIFI_KNOWN_NO_AUTO) != 0;
        uint8_t priority = (uint8_t)NET_WIFI_KNOWN_PRIORITY(flags);
        changed = s->no_auto != no_auto || s->priority != priority;
        s->no_auto = no_auto;
        s->priority = priority;
        if (changed) {
            sta.saved_dirty = true;
            sta.requests |= REQ_STORE;
            sta.kicked = true;
            wait_queue_wake_all(&sta.wake);
        }
        err = 0;
    }
    spin_unlock_irqrestore(&sta.lock, irq);
    if (changed) {
        sta.next_store_try = 0;
        char name[NET_WIFI_SSID_MAX + 1];
        ssid_text(ssid, ssid_len, name, sizeof name);
        wifi_log(KLOG_INFO, "saved network %s: %s, priority %u", name,
                 (flags & NET_WIFI_KNOWN_NO_AUTO) ? "joined only when asked"
                                                  : "joined by itself",
                 (unsigned)NET_WIFI_KNOWN_PRIORITY(flags));
    }
    return err;
}

int wifi_enable(bool on)
{
    /* With the radio switched off (K1194) the device may never have
     * started: the choice is still kept, and followed once it is on. */
    if (!usable() && !(wifi_present() && (on || radio_down_not_failed())))
        return -ENODEV;
    /* Kept for the next start (K151). The caller was checked as for any
     * change to Wi-Fi (net.c, may_change_wifi); the file is root's. */
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    bool changed = sta.radio_off_saved != !on;
    sta.radio_off_saved = !on;
    sta.radio_chosen = true;
    if (changed)
        sta.saved_dirty = true;
    sta.requests |= on ? REQ_RADIO_ON : REQ_RADIO_OFF;
    sta.kicked = true;
    wait_queue_wake_all(&sta.wake);
    spin_unlock_irqrestore(&sta.lock, flags);
    if (changed)
        sta.next_store_try = 0;
    return 0;
}

int wifi_hold_off(bool off)
{
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    sta.held_off = off;
    /* Off: down now. On: back as the saved switch says (on unless it was
     * switched off). Nothing is saved: the switch itself is not changed. */
    if (off)
        sta.requests |= REQ_RADIO_OFF;
    else if (!sta.radio_off_saved)
        sta.requests |= REQ_RADIO_ON;
    sta.kicked = true;
    wait_queue_wake_all(&sta.wake);
    spin_unlock_irqrestore(&sta.lock, flags);
    return wifi_present() ? 0 : -ENODEV;
}

int wifi_set_power_save(bool on)
{
    if (!wifi_present())
        return -ENODEV;
    if (on && power_save_boot_off())
        return -EBUSY;
    /* Kept for the next start, like the radio switch (the caller was
     * checked: net.c, may_change_wifi). */
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    bool changed = sta.ps_off_saved != !on;
    sta.ps_off_saved = !on;
    sta.ps_chosen = true;
    if (changed)
        sta.saved_dirty = true;
    sta.requests |= REQ_POWER_SAVE;
    sta.kicked = true;
    wait_queue_wake_all(&sta.wake);
    spin_unlock_irqrestore(&sta.lock, flags);
    if (changed)
        sta.next_store_try = 0;
    return 0;
}

void wifi_set_store_path(const char *path)
{
    strlcpy(store_path, path, sizeof store_path);
    uint64_t flags = spin_lock_irqsave(&sta.lock);
    secure_zero(sta.saved, sizeof sta.saved);
    sta.saved_count = 0;
    sta.saved_loaded = false;
    sta.saved_dirty = false;
    sta.radio_off_saved = sta.radio_chosen = false;
    sta.ps_off_saved = sta.ps_chosen = false;
    sta.requests |= REQ_POWER_SAVE;
    spin_unlock_irqrestore(&sta.lock, flags);
    sta.next_store_try = 0;
}
