/*
 * wifi.h - Wi-Fi in Kovalen: the station layer between a Wi-Fi driver and
 * the network stack.
 *
 * THE PIECES
 *
 *   network stack (net.c)                Ethernet frames, as from a cable
 *        |  netdev "wlan0"
 *   station layer (wifi.c)               scan list, connect, CCMP,
 *        |  struct wifi_hw_ops            802.11 <-> Ethernet; the 4-way
 *        |                                handshake is netk's (net/service.c)
 *   driver (drivers/net/iwl/, or the     moves 802.11 frames to and from the
 *   simulated AP of the tests)           air; the firmware does the rest
 *
 * A Wi-Fi card driven like this is a "FullMAC-lite": the firmware handles
 * the radio, timing, retries and power saving; Kovalen builds and reads
 * the 802.11 management frames (authentication, association), hands the
 * WPA2 key handshake to the network service netk and installs the keys
 * it makes, and encrypts the data frames itself (CCMP in software,
 * net/wifi/wpa_crypto.c).
 *
 * THE WIFI THREAD
 * Everything that talks to the driver runs on one kernel thread, "wifi":
 * it polls the hardware, runs the connection's state machine and its
 * timers, encrypts outgoing frames and decrypts incoming ones. The other
 * threads only leave requests and frames in queues for it:
 *   - the netdev's transmit (any thread, must not sleep) copies the
 *     Ethernet frame into a queue and wakes the thread;
 *   - received data, turned back into Ethernet frames, wait in another
 *     queue for the "net" thread's poll, which hands them to the stack;
 *   - system calls (scan, connect ...) set a request and wake the thread.
 * Drivers may wait for their hardware inside a hw op; frames that arrive
 * meanwhile are queued (wifi_hw_rx), never handled re-entrantly.
 */
#ifndef NET_WIFI_WIFI_H
#define NET_WIFI_WIFI_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/net.h"

#define WIFI_RATES_MAX  16
#define WIFI_RSN_IE_MAX 64

/* One network (one access point) heard in a scan. */
struct wifi_bss {
    uint8_t  bssid[6];
    uint8_t  ssid[NET_WIFI_SSID_MAX];
    uint8_t  ssid_len;
    uint8_t  channel;
    int8_t   signal_dbm;
    uint8_t  dtim_period;
    uint16_t capability;
    uint16_t beacon_interval;           /* in TU (1.024 ms)                   */
    uint32_t security;                  /* NET_WIFI_SEC_*                     */
    bool     supported;                 /* Kovalen can connect                */
    bool     ht;                        /* 802.11n capable (not used yet)     */
    uint32_t group_cipher;              /* RSN suites (ieee80211.h)           */
    uint32_t pairwise_cipher;           /* the one we would use               */
    uint16_t rsn_capabilities;
    uint8_t  rsn_ie[WIFI_RSN_IE_MAX];   /* the AP's RSN element, whole        */
    uint8_t  rsn_ie_len;
    uint8_t  rates[WIFI_RATES_MAX];     /* 500 kb/s units; bit 7 = "basic"    */
    uint8_t  rate_count;
    uint64_t tsf;                       /* the AP's clock in the frame        */
    uint64_t seen_ms;                   /* uptime when last heard             */
};

/* Parse a beacon or probe response (the whole 802.11 frame). False if it
 * is not one or is malformed. `channel` is where the radio heard it (the
 * DS element, when present, wins). */
bool wifi_parse_bss(const uint8_t *frame, size_t length, int signal_dbm,
                    unsigned channel, struct wifi_bss *out);

/* The first element `id` in a list of information elements, or NULL. */
const uint8_t *wifi_find_ie(const uint8_t *ies, size_t length, uint8_t id);

/* Why Kovalen can't connect to `bss` (NULL if it can). */
const char *wifi_unsupported_reason(const struct wifi_bss *bss);

/* "WPA2-Personal", "open", "WPA3-Personal" ... */
const char *wifi_security_name(uint32_t security);

/* Signal in dBm -> 0..100 and 0..4 bars. */
unsigned wifi_signal_quality(int signal_dbm);

/* ---- the driver's side ------------------------------------------------- */

struct wifi_hw;
struct wifi_sta;

struct wifi_hw_ops {
    /* Bring the device up: firmware, calibration, regulatory. Called once
     * on the wifi thread. 0, or an error with the reason given to
     * wifi_hw_status() first. */
    int  (*start)(struct wifi_hw *hw);
    /* Radio off (NET_WIFI_ENABLE 0); start is called again to switch on. */
    void (*stop)(struct wifi_hw *hw);
    /* Start a scan of every channel: active (probe requests for `ssid`,
     * or the broadcast SSID when ssid_len is 0) where allowed, passive
     * elsewhere. Beacons and probe responses come through wifi_hw_rx;
     * the end through wifi_hw_scan_done. 0 or an error. */
    int  (*scan)(struct wifi_hw *hw, const uint8_t *ssid, size_t ssid_len);
    void (*scan_abort)(struct wifi_hw *hw);
    /* Get ready to talk to this AP: tune to its channel, make the
     * station entries, stay there during authentication/association. */
    int  (*join)(struct wifi_hw *hw, const struct wifi_bss *bss);
    /* The AP accepted our association with this association id. */
    int  (*associated)(struct wifi_hw *hw, const struct wifi_bss *bss, uint16_t aid);
    /* Undo join/associated (after we sent or received a deauthentication). */
    void (*leave)(struct wifi_hw *hw);
    /* Send one whole 802.11 frame (header + body, no FCS; already
     * encrypted when it should be). Must not wait long. 0 or an error. */
    int  (*tx)(struct wifi_hw *hw, const uint8_t *frame, size_t length);
    /* Look at the hardware: deliver what arrived (wifi_hw_rx ...). */
    void (*poll)(struct wifi_hw *hw);
    /* Power saving while connected (may be NULL: the device always stays
     * awake). on: the radio may doze between the AP's beacons - the AP
     * keeps our frames meanwhile and says so in its beacons - and the
     * device decides when, by its traffic; off: always awake. Called
     * once the connection is up (keys in), when it ends (off, before
     * leave), and when the setting changes (wifi_set_power_save). 0 or
     * an error: the station then stays awake and says so in the log. */
    int  (*power_save)(struct wifi_hw *hw, bool on);
    /* K1194: is the radio switched off by the hardware switch or Wi-Fi
     * key (RF-kill) - asked while it is (wifi_hw_radio_switch said so),
     * the device stopped, until it says no. May be NULL: then only the
     * driver's own wifi_hw_radio_switch(hw, false) brings the radio back. */
    bool (*radio_switch_off)(struct wifi_hw *hw);
};

struct wifi_hw {
    /* --- filled in by the driver before wifi_attach --- */
    char     name[NET_NAME_MAX];        /* "Intel Wi-Fi 6 AX201"               */
    char     driver[16];                /* "iwlwifi"                           */
    char     location[16];              /* "00:14.3"                           */
    uint8_t  mac[6];                    /* may be set later: wifi_hw_set_mac   */
    bool     reports_beacons;           /* beacons of our AP arrive while connected */
    bool     interrupts;                /* its interrupts call wifi_hw_kick: the
                                         * thread's own polls can be slow (a
                                         * safety net), set and cleared as the
                                         * driver proves or loses them */
    uint32_t empty_rounds_peak;         /* the driver's interrupt storm guard:
                                         * most empty rounds counted in one
                                         * second since the last minute line
                                         * (K1330; the false-trip margin) */
    const struct wifi_hw_ops *ops;
    void    *priv;

    /* --- the station layer's --- */
    struct wifi_sta *sta;
};

/* Register a Wi-Fi device: makes the netdev "wlanN" and starts the wifi
 * thread, which calls hw->ops->start. One device at most: -EBUSY. */
int wifi_attach(struct wifi_hw *hw);

/* For drivers, on the wifi thread (from inside their ops). */
void wifi_hw_rx(struct wifi_hw *hw, const uint8_t *frame, size_t length, int signal_dbm,
                unsigned channel);
void wifi_hw_scan_done(struct wifi_hw *hw, bool aborted);
void wifi_hw_lost(struct wifi_hw *hw);              /* the AP is not heard any more */
void wifi_hw_set_mac(struct wifi_hw *hw, const uint8_t mac[6]);
/* From the driver's interrupt handler (any context): "look at the
 * hardware now" - the wifi thread runs a round at once. */
void wifi_hw_kick(struct wifi_hw *hw);
/* K1194: the hardware radio switch (RF-kill) was seen off or on (at a
 * start, or when it changes). Off: the station leaves the network
 * without a word to the AP (the radio can't send), stops scanning and
 * joining, stops the device, takes the link down and says "the radio is
 * switched off" (NET_WIFI_OFF with NET_WIFI_FLAG_RFKILL); a start that
 * failed because of it is no device problem. On: the device is started
 * again if the radio is wanted on, and the network it was on is joined
 * again. On the wifi thread, from inside an op (acted on after it). */
void wifi_hw_radio_switch(struct wifi_hw *hw, bool off);
/* What the device is doing now, in words ("Loading the firmware"). With
 * `problem`, the device is unusable and this says why. */
void wifi_hw_status(struct wifi_hw *hw, bool problem, bool firmware_missing,
                    const char *format, ...) __attribute__((format(printf, 4, 5)));

/* ---- for everyone else (SYS_NET, the shell, tests) --------------------- */

bool     wifi_present(void);                /* a device is attached         */
int      wifi_netdev_index(void);           /* its netdev index, or -1      */
void     wifi_get_status(struct net_wifi_status *out);
/* The name of the network the station is connected to (true), or false
 * when it is not connected. Only wifi.c's own lock: callable with the
 * net lock held (net/arppin.c, K807), as sending is. */
bool     wifi_connected_name(uint8_t ssid[NET_WIFI_SSID_MAX], uint8_t *length);
int      wifi_scan(void);
size_t   wifi_results(struct net_wifi_bss *out, size_t max);
/* Connect; `passphrase` may be NULL or "" (open network, or saved). */
int      wifi_connect(const uint8_t *ssid, size_t ssid_len, const char *passphrase,
                      bool save);
int      wifi_disconnect(void);
int      wifi_forget(const uint8_t *ssid, size_t ssid_len);
size_t   wifi_known(struct net_wifi_known *out, size_t max);
/* Change a saved network's NET_WIFI_KNOWN_NO_AUTO and priority (`flags` as
 * in struct net_wifi_known; OPEN is ignored). -ENOENT, -EINVAL. */
int      wifi_known_set(const uint8_t *ssid, size_t ssid_len, uint32_t flags);
/* Joining by itself: is a network of priority `p` heard at `dbm` a better
 * choice than the best so far (priority `best_p` at `best_dbm`)? The
 * higher priority wins; between equals the stronger signal. */
static inline bool wifi_auto_better(unsigned p, int dbm, unsigned best_p, int best_dbm)
{
    return p != best_p ? p > best_p : dbm > best_dbm;
}
int      wifi_enable(bool on);
/* The network-off switch (net/netaccess.c): hold the radio off (true), or
 * let it be as the saved switch says (false). The saved switch is not
 * changed; while held, wifi_enable(true) is remembered but the radio
 * stays off. 0, or -ENODEV without a Wi-Fi device (nothing to hold). */
int      wifi_hold_off(bool off);

/* Power saving while connected (struct wifi_hw_ops.power_save): on by
 * default, kept in the saved-networks file ("powersave off") from one
 * start to the next, and off for the whole boot with the boot option
 * wifips=off (then turning it on is refused: -EBUSY). -ENODEV without a
 * device. */
int      wifi_set_power_save(bool on);

/* Where saved networks (and the radio switch, K151) live: root's settings folder (root's /config),
 * which only root can read. Settable for the tests. */
#define WIFI_STORE_PATH "/home/root/Settings/wifi-networks"
void     wifi_set_store_path(const char *path);

/* Detach the device from its station (tests: the simulated AP). The
 * netdev stays (netdevs can't be removed), with its link down. */
void     wifi_detach(struct wifi_hw *hw);

/* Tests: the longest round of the Wi-Fi thread so far (ns; reset to 0
 * when asked), and the frames from the driver dropped for want of room. */
uint64_t wifi_test_round_max_ns(bool reset);
uint64_t wifi_test_rx_dropped(void);
/* K1071: beacons naming the joined AP that did not match it, ignored. */
uint64_t wifi_test_forged_beacons(void);
/* Tests: the pause between a lost connection's later reconnect tries
 * (0: back to the 3 minutes). */
void wifi_test_set_reconnect_pause(uint32_t ms);
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool wifi_test_reconnect_pause_disarm(void);
/* Tests (K354): the last WIFI_TEST_ROUNDS rounds that handled frames,
 * oldest first - each one's length on the clock, the thread's own CPU
 * time in it (the clock minus the time other threads ran on its CPU),
 * the time of it spent in CCMP, and the frames it handled each way.
 * Returns how many were copied; `reset` forgets them. */
#define WIFI_TEST_ROUNDS 256
struct wifi_test_round {
    uint64_t ns, cpu_ns, crypto_ns;
    uint16_t rx, tx;
};
size_t   wifi_test_rounds(struct wifi_test_round *out, size_t max, bool reset);
/* Tests: make `last` the last packet number used under the pairwise key
 * in use (nothing happens without one), as if that many frames had gone
 * out: the CCMP limit's tests start near 2^48 this way. */
void     wifi_test_set_tx_pn(uint64_t last);

#endif
