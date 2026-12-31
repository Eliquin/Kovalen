/*
 * simap_test.c - a simulated Wi-Fi access point, and the tests that connect
 * Kovalen's station layer to it.
 *
 * WHY
 * QEMU cannot emulate a Wi-Fi card, but everything above the driver -
 * scanning, authentication, association, the WPA2 4-way handshake, CCMP,
 * 802.11 <-> Ethernet, DHCP and ping over the air - can be tested against
 * a pretend card whose "air" is this file. The fake device implements
 * struct wifi_hw_ops (wifi.h) like a real driver; behind it sit three
 * access points:
 *
 *   "Kovalen-Test"   WPA2-Personal (CCMP), passphrase "correct horse battery",
 *                    channel 6, with a router at 192.168.77.1 that runs a
 *                    DHCP server and answers ARP and ping
 *   "Kovalen-Open"   an open network, channel 36 (5 GHz)
 *   "Kovalen-WPA3"   WPA3-only (SAE): Kovalen must refuse it, clearly
 *   an impostor      "Kovalen-Test" again, louder, on the air only when a
 *                    test switches it on (K1065): it knows no password,
 *                    so it sends message 1 and never a message 3
 *
 * The access point's side of the handshake is written here independently
 * of the station's code (netk's eapol.c): the frames are built byte by byte from
 * the standard's layout, so a mistake in the station's frame code can't
 * hide behind the same mistake on the other side. Only the vector-tested
 * primitives (PRF, HMAC-SHA-1, AES key wrap, CCMP) are shared.
 *
 * At the end the device is detached; the netdev "wlan0" stays (netdevs
 * can't be removed) with its link down, so the other network tests see
 * the machine as before.
 */
#include "test/ktest.h"
#include "net/netk_ktest.h"
#include "net/service.h"
#include "net/wifi/wifi.h"
#include "net/wifi/simap.h"
#include "net/wifi/wifi_log.h"
#include "net/wifi/ieee80211.h"
#include "net/wifi/wpa_crypto.h"
#include "net/net.h"
#include "drivers/net/netdev.h"
#include "drivers/timer.h"
#include "fs/vfs.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "mm/leakcheck.h"
#include "lib/aes.h"
#include "lib/panic.h"
#include "lib/sha1.h"
#include "lib/sha256.h"
#include "lib/kprintf.h"
#include "lib/random.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "boot/boot_info.h"             /* boot_cmdline_has */

#define SIM_PASSPHRASE  "correct horse battery"
#define SIM_GATEWAY     NET_IPV4(192, 168, 77, 1)
#define SIM_CLIENT      NET_IPV4(192, 168, 77, 50)
#define SIM_STORE       "/tmp/wifi-test-networks"
#define QUEUE_MAX       48

#define SIM_APS         4
#define IMPOSTOR        3               /* the fourth AP: see the top */
static const uint8_t ap_bssid[SIM_APS][6] = {
    { 0x02, 0x11, 0x22, 0x33, 0x44, 0x01 },
    { 0x02, 0x11, 0x22, 0x33, 0x44, 0x02 },
    { 0x02, 0x11, 0x22, 0x33, 0x44, 0x03 },
    { 0x02, 0x66, 0x66, 0x66, 0x66, 0x04 },
};
static const char *const ap_ssid[SIM_APS] = { "Kovalen-Test", "Kovalen-Open", "Kovalen-WPA3",
                                              "Kovalen-Test" };
static const uint8_t ap_channel[SIM_APS] = { 6, 36, 11, 6 };
static const int ap_signal[SIM_APS] = { -48, -63, -70, -30 };
static const uint8_t router_mac[6] = { 0x02, 0x77, 0x77, 0x77, 0x77, 0x01 };

/* The AP's RSN element: CCMP/CCMP/PSK (and for the WPA3 one: SAE, MFPR). */
static const uint8_t rsn_psk[] = { 48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
                                   1, 0, 0x00, 0x0F, 0xAC, 2, 0x00, 0x00 };
static const uint8_t rsn_sae[] = { 48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
                                   1, 0, 0x00, 0x0F, 0xAC, 8, 0xC0, 0x00 };

struct queued {
    uint64_t at_ms;
    size_t length;
    uint8_t channel;
    int8_t signal;
    uint8_t frame[1600];
};

static struct sim {
    struct wifi_hw hw;
    struct spinlock lock;
    struct queued *queue;               /* frames "in the air" toward the station */
    size_t queued;
    bool fail_start, beacons_off, wrong_mic_seen, started;
    int joined;                         /* which AP, -1 none */
    bool associated, keys_ready;
    uint8_t sta_mac[6];
    uint8_t pmk[WPA_PMK_LEN], anonce[32];
    struct wpa_ptk ptk;
    uint8_t gtk[16];
    unsigned gtk_id;
    uint64_t replay, tx_pn, group_pn, rx_pn;
    uint64_t last_sta_pn;               /* of the station's latest protected frame */
    uint64_t max_sta_pn;                /* the highest it ever used (tests reset it) */
    unsigned sta_pn_replays;            /* its frames whose PN did not go up        */
    bool ignore_eapol;                  /* a test plays the attacker: the AP doesn't hear */
    bool forge_before_msg3;             /* an attacker's message 1 just before message 3 */
    unsigned ignore_eapol_count;        /* ... and the AP doesn't hear the answer to it */
    unsigned forged_msg1_sent;
    bool lose_now;                      /* the driver says "network lost" (firmware restart) */
    bool impostor_on;                   /* the impostor AP is on the air (K1065) */
    unsigned impostor_msg2;             /* message 2s the station sent it        */
    /* Load (K170): frames handed to the station at every poll, ahead of
     * the beacon - `flood` prepared ones (CCMP, 1500 bytes), then `junk`
     * cheap ones (unprotected data, refused once the keys are in). */
    uint8_t (*flood)[1600];
    size_t flood_length, flood_count, flood_next, flood_per_poll;
    unsigned junk_per_poll;
    /* The benchmarks (simap.h): protected data from the station is only
     * counted, not decrypted - the AP's work is not the station's. */
    bool bench_tx_count_only;
    unsigned bench_tx_seen;
    uint16_t sequence;
    uint64_t next_beacon_ms, scan_done_at;
    bool scanning;
    unsigned msg1_sent, eapol_tx, auth_rx, assoc_rx, deauth_rx, data_rx, mic_failures;
    unsigned dhcp_acks, pings, group_msg2_rx, arp_replies_seen;
    bool ps_on, ps_fail;                /* power saving: as the station set it;
                                         * ps_fail: the "driver" refuses       */
    unsigned ps_calls, ps_leave_dozing;
    bool dhcp_hold;                     /* the router keeps DHCP unanswered ...  */
    unsigned dhcp_held;                 /* ... and counts what it kept           */
    uint8_t assoc_rsn[64];
    size_t assoc_rsn_len;
    uint32_t sta_ip;
    /* K1194: the hardware radio switch. `switch_off`: its position (what
     * sim_radio_switch_off reads, and what refuses a start); with
     * `switch_report` the next poll says it changed, as the Intel card's
     * RF-kill interrupt does. */
    volatile bool switch_off, switch_report;
    unsigned starts;
    /* The review's F5: with `frame_on_report` the poll that reports the
     * switch off also hands the station a frame to send (a program's,
     * just then); `tx_while_off` counts what was sent after a report of
     * off, before the station stopped the card. */
    volatile bool frame_on_report;
    bool reported_off;
    unsigned tx_while_off;
} sim = { .lock = SPINLOCK_INIT("simap") };

/* ------------------------------------------------------- the pretend air -- */

static void air(const uint8_t *frame, size_t length, unsigned delay_ms)
{
    if (sim.queued == QUEUE_MAX || length > sizeof sim.queue[0].frame)
        return;
    struct queued *q = &sim.queue[sim.queued++];
    q->at_ms = timer_uptime_ms() + delay_ms;
    q->length = length;
    memcpy(q->frame, frame, length);
    int which = sim.joined >= 0 ? sim.joined : 0;
    for (int i = 0; i < SIM_APS; i++)
        if (memcmp(frame + 10, ap_bssid[i], 6) == 0)
            which = i;
    q->channel = ap_channel[which];
    q->signal = (int8_t)ap_signal[which];
}

static void header(uint8_t *f, uint8_t fc0, uint8_t fc1, const uint8_t *a1, const uint8_t *a2,
                   const uint8_t *a3)
{
    memset(f, 0, WLAN_HDR_LEN);
    f[0] = fc0;
    f[1] = fc1;
    memcpy(f + 4, a1, 6);
    memcpy(f + 10, a2, 6);
    memcpy(f + 16, a3, 6);
    le16_put(f + 22, (uint16_t)(sim.sequence++ << 4));
}

static size_t beacon(int ap, uint8_t subtype, const uint8_t *to, uint8_t *f)
{
    static const uint8_t broadcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    header(f, subtype, 0, to ? to : broadcast, ap_bssid[ap], ap_bssid[ap]);
    size_t n = WLAN_HDR_LEN;
    le64_put(f + n, timer_uptime_ms() * 1000);
    le16_put(f + n + 8, 100);
    le16_put(f + n + 10, WLAN_CAP_ESS | (ap != 1 ? WLAN_CAP_PRIVACY : 0));
    n += 12;
    size_t len = strlen(ap_ssid[ap]);
    f[n++] = WLAN_EID_SSID;
    f[n++] = (uint8_t)len;
    memcpy(f + n, ap_ssid[ap], len);
    n += len;
    static const uint8_t rates_g[] = { WLAN_EID_RATES, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12,
                                       0x18, 0x24, WLAN_EID_EXT_RATES, 4, 0x30, 0x48, 0x60, 0x6c };
    static const uint8_t rates_a[] = { WLAN_EID_RATES, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48,
                                       0x60, 0x6c };
    if (ap_channel[ap] <= 14) {
        memcpy(f + n, rates_g, sizeof rates_g);
        n += sizeof rates_g;
        f[n++] = WLAN_EID_DS_PARAMS;
        f[n++] = 1;
        f[n++] = ap_channel[ap];
    } else {
        memcpy(f + n, rates_a, sizeof rates_a);
        n += sizeof rates_a;
    }
    f[n++] = WLAN_EID_TIM;
    f[n++] = 4;
    f[n++] = 0;
    f[n++] = 2;                         /* DTIM period */
    f[n++] = 0;
    f[n++] = 0;
    if (ap == 0 || ap == IMPOSTOR) {
        memcpy(f + n, rsn_psk, sizeof rsn_psk);
        n += sizeof rsn_psk;
    } else if (ap == 2) {
        memcpy(f + n, rsn_sae, sizeof rsn_sae);
        n += sizeof rsn_sae;
    }
    return n;
}

/* ------------------------------------------------ the AP's 4-way handshake -- */

/* The PTK (IEEE 802.11 12.7.1.3: PRF-384 over the sorted addresses and
 * nonces), the AP's own copy: the station's is netk's (user/programs/
 * netk/wpa_keys.c), and a test that shared it would prove nothing. */
static void sim_derive_ptk(const uint8_t pmk[32], const uint8_t aa[6], const uint8_t spa[6],
                           const uint8_t anonce[32], const uint8_t snonce[32],
                           struct wpa_ptk *ptk)
{
    uint8_t data[6 + 6 + 32 + 32], out[60], zero = 0, counter = 0;
    bool aa_first = memcmp(aa, spa, 6) < 0;
    memcpy(data, aa_first ? aa : spa, 6);
    memcpy(data + 6, aa_first ? spa : aa, 6);
    bool anonce_first = memcmp(anonce, snonce, 32) < 0;
    memcpy(data + 12, anonce_first ? anonce : snonce, 32);
    memcpy(data + 44, anonce_first ? snonce : anonce, 32);
    static const char label[] = "Pairwise key expansion";
    for (size_t done = 0; done < 48; done += SHA1_SIZE, counter++) {
        const void *pieces[4] = { label, &zero, data, &counter };
        size_t sizes[4] = { sizeof label - 1, 1, sizeof data, 1 };
        hmac_sha1_vector(pmk, 32, 4, pieces, sizes, out + done);
    }
    memcpy(ptk->kck, out, 16);
    memcpy(ptk->kek, out + 16, 16);
    memcpy(ptk->tk, out + 32, 16);
}

static void ap_data(const uint8_t *dest, const uint8_t *source, uint16_t type,
                    const uint8_t *payload, size_t length, bool qos)
{
    uint8_t f[1600], plain[1600];
    bool group = dest[0] & 1;
    bool protect = sim.keys_ready;
    const uint8_t *bssid = ap_bssid[sim.joined == IMPOSTOR ? IMPOSTOR : 0];
    header(f, qos ? WLAN_QOS_DATA : WLAN_DATA, WLAN_FC1_FROM_DS | (protect ? WLAN_FC1_PROTECTED : 0),
           dest, bssid, source);
    size_t h = WLAN_HDR_LEN;
    if (qos) {
        f[24] = 0;                      /* TID 0 */
        f[25] = 0;
        h += 2;
    }
    static const uint8_t snap[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };
    memcpy(plain, snap, 6);
    plain[6] = (uint8_t)(type >> 8);
    plain[7] = (uint8_t)type;
    memcpy(plain + 8, payload, length);
    size_t body = length + 8;
    if (protect) {
        int sealed = group ? ccmp_encrypt(sim.gtk, ++sim.group_pn, sim.gtk_id, f, h, plain, body,
                                          f + h, sizeof f - h)
                           : ccmp_encrypt(sim.ptk.tk, ++sim.tx_pn, 0, f, h, plain, body, f + h,
                                          sizeof f - h);
        if (sealed < 0)
            return;                     /* (a test's own mistake: nothing sent) */
        body = (size_t)sealed;
    } else {
        memcpy(f + h, plain, body);
    }
    air(f, h + body, 1);
}

/* An EAPOL-Key frame, laid out by hand (IEEE 802.11 12.7.2). */
static size_t ap_eapol(uint8_t *e, uint16_t info, uint64_t replay, const uint8_t *nonce,
                       const uint8_t *data, size_t data_length)
{
    memset(e, 0, 99);
    e[0] = 2;                           /* version */
    e[1] = 3;                           /* key */
    e[2] = (uint8_t)((95 + data_length) >> 8);
    e[3] = (uint8_t)(95 + data_length);
    e[4] = 2;                           /* RSN */
    e[5] = (uint8_t)(info >> 8);
    e[6] = (uint8_t)info;
    e[8] = 16;                          /* key length: CCMP */
    for (int i = 0; i < 8; i++)
        e[9 + i] = (uint8_t)(replay >> (56 - 8 * i));
    if (nonce)
        memcpy(e + 17, nonce, 32);
    e[97] = (uint8_t)(data_length >> 8);
    e[98] = (uint8_t)data_length;
    memcpy(e + 99, data, data_length);
    if (info & 0x0100) {
        uint8_t mic[SHA1_SIZE];
        hmac_sha1(sim.ptk.kck, 16, e, 99 + data_length, mic);
        memcpy(e + 81, mic, 16);
    }
    return 99 + data_length;
}

static void send_msg1(void)
{
    uint8_t e[128];
    random_bytes(sim.anonce, 32);
    size_t n = ap_eapol(e, 0x008A, ++sim.replay, sim.anonce, NULL, 0);
    ap_data(sim.sta_mac, ap_bssid[sim.joined == IMPOSTOR ? IMPOSTOR : 0], ETHERTYPE_EAPOL, e, n,
            false);
    sim.msg1_sent++;
}

static void deauth(uint16_t reason)
{
    uint8_t f[WLAN_HDR_LEN + 2];
    header(f, WLAN_MGMT_DEAUTH, 0, sim.sta_mac, ap_bssid[sim.joined], ap_bssid[sim.joined]);
    le16_put(f + WLAN_HDR_LEN, reason);
    air(f, sizeof f, 1);
    sim.associated = false;
    sim.keys_ready = false;
}

static bool check_mic(const uint8_t *e, size_t length, const uint8_t *kck)
{
    uint8_t copy[512], mic[SHA1_SIZE];
    if (length > sizeof copy || length < 99)
        return false;
    memcpy(copy, e, length);
    memset(copy + 81, 0, 16);
    hmac_sha1(kck, 16, copy, length, mic);
    return memcmp(mic, e + 81, 16) == 0;
}

/* Message 3: our RSN element and the GTK, wrapped with the KEK. Sent
 * after a good message 2 - and again by the tests, as an AP does when
 * message 4 got lost (the KRACK situation). */
static void send_msg3(void)
{
    uint8_t data[64], wrapped[72];
    size_t n = 0;
    memcpy(data, rsn_psk, sizeof rsn_psk);
    n += sizeof rsn_psk;
    static const uint8_t kde[8] = { 0xDD, 22, 0x00, 0x0F, 0xAC, 0x01, 0x01, 0x00 };
    memcpy(data + n, kde, sizeof kde);
    data[n + 6] = (uint8_t)sim.gtk_id;
    n += sizeof kde;
    memcpy(data + n, sim.gtk, 16);
    n += 16;
    /* 46 bytes: padded to a multiple of 8 with DD 00 (802.11 12.7.2). */
    data[n++] = 0xDD;
    while (n % 8 != 0)
        data[n++] = 0;
    if (!aes_key_wrap(sim.ptk.kek, data, n, wrapped))
        panic("simap: key data of %lu bytes can't be wrapped", (uint64_t)n);
    uint8_t m3[200];
    size_t len = ap_eapol(m3, 0x13CA, ++sim.replay, sim.anonce, wrapped, n + 8);
    ap_data(sim.sta_mac, ap_bssid[0], ETHERTYPE_EAPOL, m3, len, false);
}

static void ap_eapol_rx(const uint8_t *e, size_t length)
{
    sim.eapol_tx++;
    if (sim.ignore_eapol)
        return;
    if (sim.ignore_eapol_count > 0) {
        sim.ignore_eapol_count--;
        return;
    }
    if (length < 99 || e[1] != 3 || e[4] != 2)
        return;
    uint16_t info = (uint16_t)(e[5] << 8 | e[6]);
    size_t data_length = (size_t)(e[97] << 8 | e[98]);
    if (99 + data_length > length)
        return;
    if ((info & 0x0008) && !(info & 0x0200)) {
        /* Message 2: derive the PTK from the station's nonce, check the MIC. */
        sim_derive_ptk(sim.pmk, ap_bssid[0], sim.sta_mac, sim.anonce, e + 17, &sim.ptk);
        if (!check_mic(e, 99 + data_length, sim.ptk.kck)) {
            /* Wrong password. A real AP tries message 1 again, then gives up. */
            sim.mic_failures++;
            if (sim.mic_failures == 1)
                send_msg1();
            else
                deauth(WLAN_REASON_4WAY_TIMEOUT);
            return;
        }
        if (data_length != sim.assoc_rsn_len || memcmp(e + 99, sim.assoc_rsn, data_length) != 0) {
            deauth(WLAN_REASON_IE_MISMATCH);
            return;
        }
        if (sim.forge_before_msg3) {
            /* K35: someone else's message 1 (no MIC, a different ANonce, a
             * replay counter far ahead) reaches the station just before
             * the real message 3; its message 2 goes to the attacker. */
            sim.forge_before_msg3 = false;
            uint8_t forged[128], nonce[32];
            memset(nonce, 0xA5, sizeof nonce);
            size_t fn = ap_eapol(forged, 0x008A, sim.replay + 1000, nonce, NULL, 0);
            ap_data(sim.sta_mac, ap_bssid[0], ETHERTYPE_EAPOL, forged, fn, false);
            sim.ignore_eapol_count = 1;
            sim.forged_msg1_sent++;
        }
        send_msg3();
        return;
    }
    if ((info & 0x0008) && (info & 0x0200)) {
        /* Message 4: the keys are in use from now on. */
        if (check_mic(e, 99 + data_length, sim.ptk.kck)) {
            sim.keys_ready = true;
            sim.rx_pn = 0;
        }
        return;
    }
    if (!(info & 0x0008) && (info & 0x0200) && check_mic(e, 99 + data_length, sim.ptk.kck))
        sim.group_msg2_rx++;
}

/* The group key handshake, message 1, with the SAME key again (a repeat,
 * or an attacker replaying it after a rekey): the packet numbers go on. */
static void ap_regroup_same(void)
{
    uint8_t data[32] = { 0xDD, 22, 0x00, 0x0F, 0xAC, 0x01, 0x00, 0x00 }, wrapped[40];
    data[6] = (uint8_t)sim.gtk_id;
    memcpy(data + 8, sim.gtk, 16);
    data[24] = 0xDD;
    if (!aes_key_wrap(sim.ptk.kek, data, 32, wrapped))
        panic("simap: the key wrap refused 32 bytes");
    uint8_t e[160];
    size_t n = ap_eapol(e, 0x1382, ++sim.replay, NULL, wrapped, 40);
    ap_data(sim.sta_mac, ap_bssid[0], ETHERTYPE_EAPOL, e, n, false);
}

/* A new group key (the group key handshake, message 1). */
static void ap_rekey(void)
{
    sim.gtk_id = sim.gtk_id == 1 ? 2 : 1;
    random_bytes(sim.gtk, 16);
    uint8_t data[32] = { 0xDD, 22, 0x00, 0x0F, 0xAC, 0x01, 0x00, 0x00 }, wrapped[40];
    data[6] = (uint8_t)sim.gtk_id;
    memcpy(data + 8, sim.gtk, 16);
    data[24] = 0xDD;                    /* padding to a multiple of 8 */
    if (!aes_key_wrap(sim.ptk.kek, data, 32, wrapped))
        panic("simap: the key wrap refused 32 bytes");
    uint8_t e[160];
    size_t n = ap_eapol(e, 0x1382, ++sim.replay, NULL, wrapped, 40);
    sim.group_pn = 0;
    ap_data(sim.sta_mac, ap_bssid[0], ETHERTYPE_EAPOL, e, n, false);
}

/* ------------------------------------------- the router behind the AP -- */

static void router_ipv4(const uint8_t *dest_mac, uint32_t source, uint32_t dest, uint8_t protocol,
                        const uint8_t *payload, size_t length)
{
    uint8_t p[1500];
    p[0] = 0x45;
    p[1] = 0;
    put_be16(p + 2, (uint16_t)(20 + length));
    put_be16(p + 4, 0x1234);
    put_be16(p + 6, 0);
    p[8] = 64;
    p[9] = protocol;
    put_be16(p + 10, 0);
    put_be32(p + 12, source);
    put_be32(p + 16, dest);
    put_be16(p + 10, net_checksum(p, 20));
    memcpy(p + 20, payload, length);
    ap_data(dest_mac, router_mac, ETHERTYPE_IPV4, p, 20 + length, true);
}

static void router_dhcp(const uint8_t *m, size_t length)
{
    if (length < 240 || m[0] != 1)
        return;
    uint8_t type = 0;
    for (size_t i = 240; i + 1 < length && m[i] != 255;) {
        if (m[i] == 0) {
            i++;
            continue;
        }
        if (m[i] == 53 && m[i + 1] == 1)
            type = m[i + 2];
        i += 2 + m[i + 1];
    }
    if (type != 1 && type != 3)
        return;
    if (sim.dhcp_hold) {
        sim.dhcp_held++;                /* a renewal "in flight": no answer yet */
        return;
    }
    uint8_t udp[8 + 300];
    uint8_t *r = udp + 8;
    memset(r, 0, 300);
    r[0] = 2;
    r[1] = 1;
    r[2] = 6;
    memcpy(r + 4, m + 4, 4);            /* xid */
    put_be32(r + 16, SIM_CLIENT);       /* yiaddr */
    put_be32(r + 20, SIM_GATEWAY);
    memcpy(r + 28, m + 28, 16);         /* chaddr */
    put_be32(r + 236, 0x63825363);
    size_t o = 240;
    r[o++] = 53; r[o++] = 1; r[o++] = type == 1 ? 2 : 5;        /* offer / ack */
    r[o++] = 54; r[o++] = 4; put_be32(r + o, SIM_GATEWAY); o += 4;
    r[o++] = 1;  r[o++] = 4; put_be32(r + o, NET_IPV4(255, 255, 255, 0)); o += 4;
    r[o++] = 3;  r[o++] = 4; put_be32(r + o, SIM_GATEWAY); o += 4;
    r[o++] = 6;  r[o++] = 4; put_be32(r + o, SIM_GATEWAY); o += 4;
    r[o++] = 51; r[o++] = 4; put_be32(r + o, 3600); o += 4;
    r[o++] = 255;
    put_be16(udp, 67);
    put_be16(udp + 2, 68);
    put_be16(udp + 4, (uint16_t)(8 + o));
    put_be16(udp + 6, 0);
    static const uint8_t broadcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    router_ipv4(broadcast, SIM_GATEWAY, 0xFFFFFFFFu, IP_PROTO_UDP, udp, 8 + o);
    if (type == 3) {
        sim.dhcp_acks++;
        sim.sta_ip = SIM_CLIENT;
    }
}

static void router_rx(const uint8_t *dest, uint16_t type, const uint8_t *p, size_t length)
{
    if (type == ETHERTYPE_ARP && length >= 28) {
        if (be16(p + 6) == 1 && be32(p + 24) == SIM_GATEWAY) {
            uint8_t a[28];
            memcpy(a, p, 8);
            put_be16(a + 6, 2);
            memcpy(a + 8, router_mac, 6);
            put_be32(a + 14, SIM_GATEWAY);
            memcpy(a + 18, p + 8, 10);
            ap_data(p + 8, router_mac, ETHERTYPE_ARP, a, 28, false);
        } else if (be16(p + 6) == 2 && be32(p + 24) == SIM_GATEWAY) {
            sim.arp_replies_seen++;     /* the station answered our broadcast */
        }
        return;
    }
    if (type != ETHERTYPE_IPV4 || length < 20)
        return;
    size_t ihl = (size_t)(p[0] & 15) * 4;
    uint32_t source = be32(p + 12), destination = be32(p + 16);
    if (p[9] == IP_PROTO_UDP && length >= ihl + 8 && be16(p + ihl + 2) == 67) {
        router_dhcp(p + ihl + 8, length - ihl - 8);
    } else if (p[9] == IP_PROTO_ICMP && destination == SIM_GATEWAY && length >= ihl + 8 &&
               p[ihl] == 8 && memcmp(dest, router_mac, 6) == 0) {
        uint8_t icmp[1500];
        size_t n = length - ihl;
        memcpy(icmp, p + ihl, n);
        icmp[0] = 0;
        put_be16(icmp + 2, 0);
        put_be16(icmp + 2, net_checksum(icmp, n));
        router_ipv4(sim.sta_mac, SIM_GATEWAY, source, IP_PROTO_ICMP, icmp, n);
        sim.pings++;
    }
}

/* ------------------------------------------------------ the device ops -- */

static int sim_start(struct wifi_hw *hw)
{
    sim.starts++;
    sim.reported_off = false;
    if (sim.switch_off) {
        /* As the Intel driver: refused, the switch told (K1194), and its
         * "can't start" status (iwl_pcie.c fail()). */
        wifi_hw_radio_switch(hw, true);
        wifi_hw_status(hw, true, false, "Wi-Fi firmware: the radio is switched off");
        return -EPERM;
    }
    if (sim.fail_start) {
        wifi_hw_status(hw, true, true, "Firmware missing: simulated-firmware.ucode");
        return -ENOENT;
    }
    sim.started = true;
    return 0;
}

static void sim_stop(struct wifi_hw *hw)
{
    (void)hw;
    sim.started = false;
    sim.reported_off = false;
}

static int sim_scan(struct wifi_hw *hw, const uint8_t *ssid, size_t ssid_len)
{
    (void)hw;
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    uint8_t f[300];
    for (int ap = 0; ap < (sim.impostor_on ? SIM_APS : 3); ap++) {
        size_t n = beacon(ap, WLAN_MGMT_BEACON, NULL, f);
        air(f, n, 5 + 3 * (unsigned)ap);
        if (ssid_len == 0 || (ssid_len == strlen(ap_ssid[ap]) &&
                              memcmp(ssid, ap_ssid[ap], ssid_len) == 0)) {
            n = beacon(ap, WLAN_MGMT_PROBE_RESP, sim.hw.mac, f);
            air(f, n, 10 + 3 * (unsigned)ap);
        }
    }
    sim.scanning = true;
    sim.scan_done_at = timer_uptime_ms() + 60;
    spin_unlock_irqrestore(&sim.lock, flags);
    return 0;
}

static void sim_scan_abort(struct wifi_hw *hw)
{
    (void)hw;
    sim.scanning = false;
}

static int sim_join(struct wifi_hw *hw, const struct wifi_bss *bss)
{
    (void)hw;
    sim.joined = -1;
    for (int i = 0; i < SIM_APS; i++)
        if (memcmp(bss->bssid, ap_bssid[i], 6) == 0)
            sim.joined = i;
    return sim.joined >= 0 ? 0 : -EIO;
}

static int sim_associated(struct wifi_hw *hw, const struct wifi_bss *bss, uint16_t aid)
{
    (void)hw;
    (void)bss;
    return aid == 1 ? 0 : -EIO;
}

static void sim_leave(struct wifi_hw *hw)
{
    (void)hw;
    if (sim.ps_on)
        sim.ps_leave_dozing++;          /* the station must wake it first */
    sim.joined = -1;
    sim.associated = false;
    sim.keys_ready = false;
}

static int sim_tx(struct wifi_hw *hw, const uint8_t *f, size_t length)
{
    (void)hw;
    if (sim.reported_off)
        sim.tx_while_off++;
    if (length < WLAN_HDR_LEN || sim.joined < 0)
        return 0;
    int ap = sim.joined;
    if (memcmp(f + 4, ap_bssid[ap], 6) != 0)
        return 0;
    memcpy(sim.sta_mac, f + 10, 6);
    uint8_t type = f[0] & 0x0C, subtype = f[0] & 0xF0;
    uint8_t r[300];
    if (type == WLAN_FC_TYPE_MGMT && subtype == WLAN_MGMT_AUTH) {
        sim.auth_rx++;
        header(r, WLAN_MGMT_AUTH, 0, sim.sta_mac, ap_bssid[ap], ap_bssid[ap]);
        le16_put(r + 24, 0);
        le16_put(r + 26, 2);
        le16_put(r + 28, ap == 2 ? 13 : 0);     /* WPA3 AP: "algorithm not supported" */
        air(r, 30, 2);
    } else if (type == WLAN_FC_TYPE_MGMT && subtype == WLAN_MGMT_ASSOC_REQ) {
        sim.assoc_rx++;
        const uint8_t *ies = f + WLAN_HDR_LEN + 4;
        size_t ies_length = length - WLAN_HDR_LEN - 4;
        const uint8_t *ssid = wifi_find_ie(ies, ies_length, WLAN_EID_SSID);
        const uint8_t *rsn = wifi_find_ie(ies, ies_length, WLAN_EID_RSN);
        uint16_t status = 0;
        if (ssid == NULL || ssid[1] != strlen(ap_ssid[ap]) ||
            memcmp(ssid + 2, ap_ssid[ap], ssid[1]) != 0)
            status = 1;
        if (ap == 0 && (rsn == NULL || rsn[1] + 2u > sizeof sim.assoc_rsn))
            status = 43;                /* invalid RSN element */
        if (ap == 0 && rsn != NULL && rsn[1] + 2u <= sizeof sim.assoc_rsn) {
            sim.assoc_rsn_len = rsn[1] + 2u;
            memcpy(sim.assoc_rsn, rsn, sim.assoc_rsn_len);
        }
        header(r, WLAN_MGMT_ASSOC_RESP, 0, sim.sta_mac, ap_bssid[ap], ap_bssid[ap]);
        le16_put(r + 24, WLAN_CAP_ESS);
        le16_put(r + 26, status);
        le16_put(r + 28, 0xC001);       /* AID 1, with the two top bits set */
        r[30] = WLAN_EID_RATES;
        r[31] = 1;
        r[32] = 0x8c;
        air(r, 33, 2);
        if (status == 0) {
            sim.associated = true;
            sim.keys_ready = false;
            sim.mic_failures = 0;
            sim.replay = 0;
            sim.tx_pn = 0;
            if (ap == 0 || ap == IMPOSTOR)
                send_msg1();
        }
    } else if (type == WLAN_FC_TYPE_MGMT && (subtype == WLAN_MGMT_DEAUTH ||
                                             subtype == WLAN_MGMT_DISASSOC)) {
        sim.deauth_rx++;
        sim.associated = false;
        sim.keys_ready = false;
    } else if (type == WLAN_FC_TYPE_DATA && sim.associated) {
        if ((f[1] & 3) != WLAN_FC1_TO_DS)
            return 0;
        size_t h = wlan_header_length(f);
        uint8_t plain[1600];
        const uint8_t *body = f + h;
        size_t body_length = length - h;
        if ((f[1] & WLAN_FC1_PROTECTED) && sim.bench_tx_count_only) {
            __atomic_fetch_add(&sim.bench_tx_seen, 1, __ATOMIC_RELEASE);
            return 0;
        }
        if (f[1] & WLAN_FC1_PROTECTED) {
            uint64_t pn;
            if (!sim.keys_ready || length < h + 16 ||
                !ccmp_decrypt(sim.ptk.tk, f, h, f + h, length - h, plain, sizeof plain, &pn))
                return 0;
            if (pn <= sim.rx_pn) {
                sim.sta_pn_replays++;   /* a PN the station used before: never right */
                return 0;
            }
            sim.rx_pn = pn;
            sim.last_sta_pn = pn;
            if (pn > sim.max_sta_pn)
                sim.max_sta_pn = pn;
            body = plain;
            body_length = length - h - 16;
        } else if (sim.keys_ready) {
            return 0;
        }
        if (body_length < 8)
            return 0;
        uint16_t ethertype = (uint16_t)(body[6] << 8 | body[7]);
        if (ap == IMPOSTOR) {
            /* Without the password it can't check message 2 or make a
             * message 3: it says nothing more. */
            if (ethertype == ETHERTYPE_EAPOL)
                sim.impostor_msg2++;
            return 0;
        }
        sim.data_rx++;
        if (ethertype == ETHERTYPE_EAPOL)
            ap_eapol_rx(body + 8, body_length - 8);
        else
            router_rx(f + 16, ethertype, body + 8, body_length - 8);
    }
    return 0;
}

static void sim_flood(struct wifi_hw *hw)
{
    size_t count = __atomic_load_n(&sim.flood_count, __ATOMIC_ACQUIRE);
    for (size_t n = 0; n < sim.flood_per_poll && sim.flood_next < count; n++)
        wifi_hw_rx(hw, sim.flood[sim.flood_next++], sim.flood_length, -40, ap_channel[0]);
    if (sim.junk_per_poll > 0) {
        uint8_t f[WLAN_HDR_LEN + 8 + 64];
        header(f, WLAN_DATA, WLAN_FC1_FROM_DS, sim.sta_mac, ap_bssid[0], router_mac);
        memset(f + WLAN_HDR_LEN, 0, sizeof f - WLAN_HDR_LEN);
        for (unsigned n = 0; n < sim.junk_per_poll; n++)
            wifi_hw_rx(hw, f, sizeof f, -40, ap_channel[0]);
    }
}

static void sim_poll(struct wifi_hw *hw)
{
    uint64_t now = timer_uptime_ms();
    sim_flood(hw);
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    if (sim.associated && !sim.beacons_off && now >= sim.next_beacon_ms) {
        uint8_t f[300];
        size_t n = beacon(sim.joined, WLAN_MGMT_BEACON, NULL, f);
        air(f, n, 0);
        sim.next_beacon_ms = now + 100;
    }
    for (size_t i = 0; i < sim.queued;) {
        if (sim.queue[i].at_ms > now) {
            i++;
            continue;
        }
        struct queued q = sim.queue[i];
        memmove(&sim.queue[i], &sim.queue[i + 1], (sim.queued - i - 1) * sizeof sim.queue[0]);
        sim.queued--;
        spin_unlock_irqrestore(&sim.lock, flags);
        wifi_hw_rx(hw, q.frame, q.length, q.signal, q.channel);
        flags = spin_lock_irqsave(&sim.lock);
    }
    bool done = sim.scanning && now >= sim.scan_done_at;
    if (done)
        sim.scanning = false;
    bool lose = sim.lose_now;
    sim.lose_now = false;
    bool report = sim.switch_report;
    sim.switch_report = false;
    spin_unlock_irqrestore(&sim.lock, flags);
    if (report) {
        wifi_hw_radio_switch(hw, sim.switch_off);
        if (sim.switch_off)
            sim.reported_off = true;
        if (sim.switch_off && sim.frame_on_report) {
            /* A program's frame, just now: to the gateway, an EtherType
             * nobody reads. */
            sim.frame_on_report = false;
            struct netdev *dev = netdev_at((size_t)wifi_netdev_index());
            uint8_t e[60];
            memset(e, 0, sizeof e);
            memcpy(e, ap_bssid[sim.joined >= 0 ? sim.joined : 0], 6);
            memcpy(e + 6, hw->mac, 6);
            e[12] = 0x88;
            e[13] = 0xB5;
            if (dev != NULL)
                (void)dev->ops->transmit(dev, e, sizeof e);
        }
    }
    if (done)
        wifi_hw_scan_done(hw, false);
    if (lose) {
        /* As the Intel driver does after restarting its firmware: the
         * new firmware knows no AP, so neither does the simulated one. */
        sim.associated = sim.keys_ready = false;
        wifi_hw_lost(hw);
    }
}

/* Power saving (K399): a real driver tells its firmware; this one
 * remembers what it was told, and may refuse (ps_fail). Only while
 * associated may it be switched on. */
static int sim_power_save(struct wifi_hw *hw, bool on)
{
    (void)hw;
    sim.ps_calls++;
    if (on && (!sim.associated || sim.ps_fail))
        return sim.ps_fail ? -EIO : -ENOTCONN;
    sim.ps_on = on;
    return 0;
}

static bool sim_radio_switch_off(struct wifi_hw *hw)
{
    (void)hw;
    return sim.switch_off;
}

static const struct wifi_hw_ops sim_ops = {
    .start = sim_start, .stop = sim_stop, .scan = sim_scan, .scan_abort = sim_scan_abort,
    .join = sim_join, .associated = sim_associated, .leave = sim_leave, .tx = sim_tx,
    .poll = sim_poll, .power_save = sim_power_save, .radio_switch_off = sim_radio_switch_off,
};

/* ------------------------------------------------------------- helpers -- */

#define WAIT_UNTIL(condition, ms) ({                                         \
    uint64_t wait_end_ = timer_uptime_ms() + (ms);                           \
    while (!(condition) && timer_uptime_ms() < wait_end_)                    \
        thread_sleep_ms(10);                                                 \
    (condition);                                                             \
})

static struct net_wifi_status status_now(void)
{
    struct net_wifi_status s;
    wifi_get_status(&s);
    return s;
}

static bool sim_attach(bool fail_start)
{
    if (sim.queue == NULL)
        sim.queue = kcalloc(QUEUE_MAX, sizeof *sim.queue);
    if (sim.queue == NULL)
        return false;
    sim.queued = 0;
    sim.joined = -1;
    sim.fail_start = fail_start;
    sim.beacons_off = false;
    sim.associated = sim.keys_ready = false;
    sim.flood_count = sim.flood_next = sim.flood_per_poll = 0;
    sim.junk_per_poll = 0;
    sim.ps_on = sim.ps_fail = false;
    sim.impostor_on = false;
    sim.impostor_msg2 = 0;
    sim.switch_report = false;          /* (switch_off: the caller's) */
    memset(&sim.hw, 0, sizeof sim.hw);
    strlcpy(sim.hw.name, "Simulated Wi-Fi (tests)", sizeof sim.hw.name);
    strlcpy(sim.hw.driver, "simap", sizeof sim.hw.driver);
    strlcpy(sim.hw.location, "virtual", sizeof sim.hw.location);
    static const uint8_t mac[6] = { 0x02, 0x4C, 0x4F, 0x53, 0x00, 0x01 };
    memcpy(sim.hw.mac, mac, 6);
    sim.hw.reports_beacons = true;
    sim.hw.ops = &sim_ops;
    wpa_passphrase_to_pmk(SIM_PASSPHRASE, (const uint8_t *)ap_ssid[0], strlen(ap_ssid[0]),
                          sim.pmk);
    random_bytes(sim.gtk, 16);
    sim.gtk_id = 1;
    return wifi_attach(&sim.hw) == 0;
}

static bool connect_by_name(const char *ssid, const char *passphrase, bool save)
{
    return wifi_connect((const uint8_t *)ssid, strlen(ssid), passphrase, save) == 0;
}

/* Does the saved-networks file have a line for a network? */
static bool store_has_a_network(void)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(SIM_STORE, 8192, &data, &size) < 0)
        return false;
    bool found = false;
    const char *t = data;
    for (size_t i = 0; i + 4 <= size; i++)
        if ((i == 0 || t[i - 1] == '\n') && (memcmp(t + i, "psk ", 4) == 0 ||
                                              memcmp(t + i, "open", 4) == 0))
            found = true;
    kfree(data);
    return found;
}

/* -------------------------------------------------------------- the tests -- */

KTEST(wifi_bss_parser_reads_security)
{
    uint8_t f[300];
    struct wifi_bss b;
    sim.sequence = 0;
    size_t n = beacon(0, WLAN_MGMT_BEACON, NULL, f);
    KCHECK(wifi_parse_bss(f, n, -50, 1, &b));
    KCHECK_EQ(b.ssid_len, 12);
    KCHECK(memcmp(b.ssid, "Kovalen-Test", 12) == 0);
    KCHECK_EQ(b.channel, 6);                        /* the DS element wins */
    KCHECK_EQ(b.security, NET_WIFI_SEC_WPA2_PSK);
    KCHECK(b.supported);
    KCHECK_EQ(b.rsn_ie_len, sizeof rsn_psk);
    KCHECK_EQ(b.rate_count, 12);
    KCHECK_EQ(b.dtim_period, 2);
    KCHECK_EQ(b.beacon_interval, 100);

    n = beacon(1, WLAN_MGMT_BEACON, NULL, f);
    KCHECK(wifi_parse_bss(f, n, -60, 36, &b));
    KCHECK_EQ(b.security, NET_WIFI_SEC_OPEN);
    KCHECK(b.supported);

    n = beacon(2, WLAN_MGMT_BEACON, NULL, f);
    KCHECK(wifi_parse_bss(f, n, -60, 11, &b));
    KCHECK_EQ(b.security, NET_WIFI_SEC_WPA3_SAE);
    KCHECK(!b.supported);
    KCHECK(wifi_unsupported_reason(&b) != NULL);

    /* Damaged frames are refused whole: an element running off the end,
     * an SSID longer than 32 bytes, a frame too short to have the fields. */
    n = beacon(0, WLAN_MGMT_BEACON, NULL, f);
    KCHECK(!wifi_parse_bss(f, n - 1, -50, 1, &b));
    f[WLAN_HDR_LEN + 12 + 1] = 33;
    KCHECK(!wifi_parse_bss(f, n, -50, 1, &b));
    KCHECK(!wifi_parse_bss(f, WLAN_HDR_LEN + 5, -50, 1, &b));
    /* Not a beacon at all. */
    n = beacon(0, WLAN_MGMT_BEACON, NULL, f);
    f[0] = WLAN_MGMT_AUTH;
    KCHECK(!wifi_parse_bss(f, n, -50, 1, &b));

    /* TKIP for broadcasts (WPA2 "mixed mode"), and required 802.11w. */
    n = beacon(0, WLAN_MGMT_BEACON, NULL, f);
    for (size_t i = 0; i + sizeof rsn_psk <= n; i++)
        if (memcmp(f + i, rsn_psk, sizeof rsn_psk) == 0) {
            f[i + 7] = 2;                           /* group: TKIP */
            KCHECK(wifi_parse_bss(f, n, -50, 1, &b));
            KCHECK(!b.supported);
            f[i + 7] = 4;
            f[i + 20] = 0x40;                       /* MFPR */
            KCHECK(wifi_parse_bss(f, n, -50, 1, &b));
            KCHECK(!b.supported);
            break;
        }
    KCHECK_EQ(wifi_signal_quality(-30), 100);
    KCHECK_EQ(wifi_signal_quality(-95), 0);
    KCHECK_EQ(wifi_signal_quality(-65), 50);
}

KTEST(wifi_without_a_device_says_so)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct net_wifi_status s = status_now();
    KCHECK_EQ(s.state, NET_WIFI_NO_DEVICE);
    KCHECK(s.generation != 0);
    KCHECK_EQ(wifi_scan(), -ENODEV);
    KCHECK_EQ(wifi_connect((const uint8_t *)"x", 1, "password", false), -ENODEV);
    KCHECK_EQ(wifi_disconnect(), -ENODEV);
}

KTEST(wifi_device_that_fails_to_start_leaves_the_system_working)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    KCHECK(sim_attach(true));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_UNAVAILABLE, 3000));
    struct net_wifi_status s = status_now();
    KCHECK(s.flags & NET_WIFI_FLAG_FIRMWARE_MISSING);
    KCHECK(strstr(s.message, "Firmware missing") != NULL);
    KCHECK_STR_EQ(s.device, "Simulated Wi-Fi (tests)");
    KCHECK_EQ(wifi_scan(), -ENODEV);
    /* The adapter is listed, with its link down; nothing else changed. */
    int index = wifi_netdev_index();
    KCHECK(index >= 0);
    struct netdev *dev = netdev_at((size_t)index);
    KCHECK(dev != NULL && dev->wireless && !dev->link_up);
    KCHECK(strncmp(dev->ifname, "wlan", 4) == 0);
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
}

KTEST_WITH_NETK(wifi_sim_ap_scan_wpa2_connect_dhcp_ping)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    int index = wifi_netdev_index();
    KCHECK(index >= 0);
    struct netdev *dev = netdev_at((size_t)index);
    KCHECK(memcmp(dev->mac, sim.hw.mac, 6) == 0);

    /* Scan: all three networks, strongest first, with their security. */
    KCHECK_EQ(wifi_scan(), 0);
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_SCANNING) &&
                      status_now().results >= 3, 3000));
    struct net_wifi_bss list[8];
    size_t n = wifi_results(list, 8);
    KCHECK_EQ(n, 3);
    KCHECK_STR_EQ(list[0].ssid, "Kovalen-Test");
    KCHECK_EQ(list[0].channel, 6);
    KCHECK_EQ(list[0].frequency_mhz, 2437);
    KCHECK_EQ(list[0].security, NET_WIFI_SEC_WPA2_PSK);
    KCHECK(list[0].flags & NET_WIFI_BSS_SUPPORTED);
    KCHECK_STR_EQ(list[1].ssid, "Kovalen-Open");
    KCHECK_EQ(list[1].frequency_mhz, 5180);
    KCHECK_EQ(list[2].security, NET_WIFI_SEC_WPA3_SAE);
    KCHECK(!(list[2].flags & NET_WIFI_BSS_SUPPORTED));

    /* WPA3 only: refused with a clear reason, nothing sent to the AP. */
    unsigned auths = sim.auth_rx;
    KCHECK(connect_by_name("Kovalen-WPA3", "whatever-password", false));
    KCHECK(WAIT_UNTIL(status_now().flags & NET_WIFI_FLAG_FAILED, 3000));
    KCHECK_EQ(status_now().reason, NET_WIFI_FAIL_UNSUPPORTED);
    KCHECK(strstr(status_now().message, "WPA3") != NULL);
    KCHECK_EQ(sim.auth_rx, auths);

    /* A network that isn't there. */
    KCHECK(connect_by_name("Nobody-Here", "", false));
    KCHECK(WAIT_UNTIL(status_now().reason == NET_WIFI_FAIL_NOT_FOUND, 3000));

    /* The wrong password: the AP rejects message 2's MIC and gives up. */
    KCHECK(connect_by_name("Kovalen-Test", "not the password", false));
    KCHECK(WAIT_UNTIL(status_now().reason == NET_WIFI_FAIL_PASSWORD, 8000));
    KCHECK(sim.mic_failures >= 1);
    KCHECK(!dev->link_up);
    /* ...and the passphrase is in no log. */
    char *text = kmalloc(WIFI_LOG_SIZE + 1);
    KCHECK(text != NULL);
    wifi_log_text(text, WIFI_LOG_SIZE + 1);
    KCHECK(strstr(text, "not the password") == NULL);
    KCHECK(strstr(text, SIM_PASSPHRASE) == NULL);
    KCHECK(strstr(text, "netk answered the access point's message 1") != NULL);

    /* The right password, saved: the handshake, keys, DHCP over CCMP. */
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, true));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 5000));
    struct net_wifi_status s = status_now();
    KCHECK_STR_EQ(s.ssid, "Kovalen-Test");
    KCHECK(memcmp(s.bssid, ap_bssid[0], 6) == 0);
    KCHECK_EQ(s.channel, 6);
    KCHECK_EQ(s.security, NET_WIFI_SEC_WPA2_PSK);
    KCHECK(s.signal_dbm <= -40 && s.signal_dbm >= -60);
    KCHECK(sim.keys_ready);
    KCHECK(WAIT_UNTIL(dev->link_up, 2000));
    KCHECK(WAIT_UNTIL(dev->ip.address == SIM_CLIENT, 10000));
    KCHECK_EQ(dev->ip.gateway, SIM_GATEWAY);
    KCHECK(sim.dhcp_acks >= 1);
    KCHECK(WAIT_UNTIL(status_now().flags & NET_WIFI_FLAG_ONLINE, 1000));
    KCHECK(status_now().flags & NET_WIFI_FLAG_SAVED);

    /* Ping the router behind the AP: ARP, then ICMP, both ways encrypted. */
    struct net_ping_result r;
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);
    KCHECK_EQ(r.address, SIM_GATEWAY);
    KCHECK_EQ(r.bytes, NET_PING_PAYLOAD);
    KCHECK(sim.pings >= 1);

    /* A new group key; then a broadcast under it must reach the stack:
     * the router asks "who has 192.168.77.50?" and the station answers. */
    unsigned group = sim.group_msg2_rx;
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    ap_rekey();
    spin_unlock_irqrestore(&sim.lock, flags);
    KCHECK(WAIT_UNTIL(sim.group_msg2_rx > group, 2000));
    uint8_t arp[28];
    put_be16(arp, 1);
    put_be16(arp + 2, ETHERTYPE_IPV4);
    arp[4] = 6;
    arp[5] = 4;
    put_be16(arp + 6, 1);
    memcpy(arp + 8, router_mac, 6);
    put_be32(arp + 14, SIM_GATEWAY);
    memset(arp + 18, 0, 6);
    put_be32(arp + 24, SIM_CLIENT);
    static const uint8_t broadcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    unsigned replies = sim.arp_replies_seen;
    flags = spin_lock_irqsave(&sim.lock);
    ap_data(broadcast, router_mac, ETHERTYPE_ARP, arp, 28, false);
    spin_unlock_irqrestore(&sim.lock, flags);
    KCHECK(WAIT_UNTIL(sim.arp_replies_seen > replies, 2000));

    /* A replayed frame (the same packet number again) is dropped. */
    uint64_t dropped = dev->rx_packets;
    flags = spin_lock_irqsave(&sim.lock);
    sim.group_pn--;                     /* the next broadcast repeats a PN */
    ap_data(broadcast, router_mac, ETHERTYPE_ARP, arp, 28, false);
    spin_unlock_irqrestore(&sim.lock, flags);
    thread_sleep_ms(100);
    KCHECK_EQ(dev->rx_packets, dropped);

    /* KRACK on the group key (CVE-2017-13080): the same group key sent
     * again must not set its packet number back - an old broadcast stays
     * a replay. */
    group = sim.group_msg2_rx;
    flags = spin_lock_irqsave(&sim.lock);
    ap_regroup_same();
    spin_unlock_irqrestore(&sim.lock, flags);
    KCHECK(WAIT_UNTIL(sim.group_msg2_rx > group, 2000));
    flags = spin_lock_irqsave(&sim.lock);
    sim.group_pn = 0;                   /* PN 1 again: long used */
    ap_data(broadcast, router_mac, ETHERTYPE_ARP, arp, 28, false);
    spin_unlock_irqrestore(&sim.lock, flags);
    thread_sleep_ms(100);
    KCHECK_EQ(dev->rx_packets, dropped);
    flags = spin_lock_irqsave(&sim.lock);
    sim.group_pn = 1000;                /* (on with fresh numbers) */
    spin_unlock_irqrestore(&sim.lock, flags);

    /* KRACK on the pairwise key (CVE-2017-13077): message 3 again (as if
     * our message 4 got lost) is answered, but the keys are not installed
     * again - our packet numbers go on instead of starting over. */
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);
    uint64_t pn_before = sim.last_sta_pn;
    unsigned eapols = sim.eapol_tx;
    flags = spin_lock_irqsave(&sim.lock);
    send_msg3();
    spin_unlock_irqrestore(&sim.lock, flags);
    KCHECK(WAIT_UNTIL(sim.eapol_tx > eapols, 2000));            /* message 4 again */
    KCHECK(sim.last_sta_pn > pn_before);
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);
    KCHECK(sim.last_sta_pn > pn_before + 1);
    KCHECK_EQ(status_now().state, NET_WIFI_CONNECTED);

    /* A forged message 1 (no MIC; anyone can send one) changes nothing:
     * the keys in use stay, and its replay counter doesn't lock out the
     * real AP. */
    uint8_t forged[128];
    flags = spin_lock_irqsave(&sim.lock);
    uint64_t real_replay = sim.replay;
    uint8_t fake_nonce[32];
    memset(fake_nonce, 0x5A, sizeof fake_nonce);
    sim.ignore_eapol = true;            /* (the answer goes to the attacker) */
    size_t fn = ap_eapol(forged, 0x008A, real_replay + 1000000, fake_nonce, NULL, 0);
    ap_data(sim.sta_mac, ap_bssid[0], ETHERTYPE_EAPOL, forged, fn, false);
    spin_unlock_irqrestore(&sim.lock, flags);
    thread_sleep_ms(100);
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);              /* old keys still work */
    sim.ignore_eapol = false;
    group = sim.group_msg2_rx;
    flags = spin_lock_irqsave(&sim.lock);
    ap_rekey();                         /* the real AP's next counter is accepted */
    spin_unlock_irqrestore(&sim.lock, flags);
    KCHECK(WAIT_UNTIL(sim.group_msg2_rx > group, 2000));

    /* A group-addressed EAPOL frame is not part of any handshake. */
    group = sim.group_msg2_rx;
    flags = spin_lock_irqsave(&sim.lock);
    uint8_t e2[160];
    uint8_t data2[32] = { 0xDD, 22, 0x00, 0x0F, 0xAC, 0x01, 0x00, 0x00 }, wrapped2[40];
    data2[6] = (uint8_t)sim.gtk_id;
    memcpy(data2 + 8, sim.gtk, 16);
    data2[24] = 0xDD;
    if (!aes_key_wrap(sim.ptk.kek, data2, 32, wrapped2))
        panic("simap: the key wrap refused 32 bytes");
    size_t n2 = ap_eapol(e2, 0x1382, ++sim.replay, NULL, wrapped2, 40);
    ap_data(broadcast, ap_bssid[0], ETHERTYPE_EAPOL, e2, n2, false);
    spin_unlock_irqrestore(&sim.lock, flags);
    thread_sleep_ms(100);
    KCHECK_EQ(sim.group_msg2_rx, group);

    /* The network is saved: only its key, in a file only root can read. */
    struct net_wifi_known known[4];
    KCHECK_EQ(wifi_known(known, 4), 1);
    KCHECK_STR_EQ(known[0].ssid, "Kovalen-Test");
    KCHECK(WAIT_UNTIL(vfs_stat(SIM_STORE, &(struct file_info){ 0 }) == 0, 7000));
    void *data = NULL;
    size_t size = 0;
    KCHECK_EQ(vfs_read_whole(SIM_STORE, 8192, &data, &size), 0);
    memcpy(text, data, size < WIFI_LOG_SIZE ? size : WIFI_LOG_SIZE);
    text[size < WIFI_LOG_SIZE ? size : WIFI_LOG_SIZE] = '\0';
    kfree(data);
    KCHECK(strstr(text, SIM_PASSPHRASE) == NULL);
    KCHECK(strstr(text, "psk 4b6f76616c656e2d54657374 ") != NULL);     /* "Kovalen-Test" */
    struct file_info info;
    KCHECK_EQ(vfs_stat(SIM_STORE, &info), 0);
    KCHECK_EQ(info.mode & 077, 0);

    /* The AP sends us away: the station reconnects by itself (saved key). */
    unsigned assocs = sim.assoc_rx;
    flags = spin_lock_irqsave(&sim.lock);
    deauth(WLAN_REASON_INACTIVITY);
    spin_unlock_irqrestore(&sim.lock, flags);
    KCHECK(WAIT_UNTIL(status_now().state != NET_WIFI_CONNECTED, 2000));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED && sim.assoc_rx > assocs, 8000));
    KCHECK(WAIT_UNTIL(dev->ip.address == SIM_CLIENT, 10000));
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);

    /* The AP goes silent (no beacons): "lost", then reconnects when back. */
    sim.beacons_off = true;
    KCHECK(WAIT_UNTIL(status_now().reason == NET_WIFI_FAIL_LOST, 15000));
    sim.beacons_off = false;
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 10000));

    /* Disconnect: deauthentication sent, link down, address gone. */
    unsigned deauths = sim.deauth_rx;
    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK(sim.deauth_rx > deauths);
    KCHECK(WAIT_UNTIL(!dev->link_up && dev->ip.address == 0, 3000));

    /* Connect again without a passphrase: the saved key is used. */
    KCHECK(connect_by_name("Kovalen-Test", "", false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 5000));
    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));

    /* A network we know a password for, offered OPEN under its name, is
     * an impostor (an "evil twin"): never joined without encryption. */
    auths = sim.auth_rx;
    KCHECK(connect_by_name("Kovalen-Open", "a password it doesn't have", false));
    KCHECK(WAIT_UNTIL(status_now().flags & NET_WIFI_FLAG_FAILED, 5000));
    KCHECK_EQ(status_now().reason, NET_WIFI_FAIL_AUTH);
    KCHECK(strstr(status_now().message, "impostor") != NULL);
    KCHECK_EQ(sim.auth_rx, auths);

    /* An open network. */
    KCHECK(connect_by_name("Kovalen-Open", "", false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 5000));
    KCHECK_EQ(status_now().security, NET_WIFI_SEC_OPEN);
    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));

    /* Forget: gone from the list and the file. */
    KCHECK_EQ(wifi_forget((const uint8_t *)"Kovalen-Test", 12), 0);
    KCHECK_EQ(wifi_forget((const uint8_t *)"Kovalen-Test", 12), -ENOENT);
    KCHECK_EQ(wifi_known(known, 4), 0);
    KCHECK(WAIT_UNTIL(!store_has_a_network(), 8000));

    /* The user-mode side: the system call's checks, the programs. */
    const char *argv[] = { "nettest", "wifi" };
    struct cred user = CRED_USER;
    struct process *p;
    KCHECK_EQ(process_spawn_as("nettest", argv, 2, NULL, "/", 0, &user, &p), 0);
    int code = -1;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    KCHECK_EQ(code, 0);

    kfree(text);
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    KCHECK(!dev->link_up);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/* K35: a forged message 1 between the real message 1 and message 3 used
 * to replace the ANonce (and keys) the station remembered, so the real
 * message 3 was "wrong" and the handshake stalled until it timed out.
 * The station keeps the last two; the real message 3 completes it, on
 * the first association. */
KTEST_WITH_NETK(wifi_sim_ap_forged_msg1_mid_handshake_still_connects)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK_EQ(wifi_scan(), 0);
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_SCANNING) &&
                      status_now().results >= 3, 3000));

    unsigned assocs = sim.assoc_rx, forged = sim.forged_msg1_sent, msg1s = sim.msg1_sent;
    sim.ignore_eapol = false;
    sim.ignore_eapol_count = 0;
    sim.forge_before_msg3 = true;
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    /* Well inside the handshake's time limit: no second try needed. */
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 3000));
    KCHECK_EQ(sim.forged_msg1_sent, forged + 1);
    KCHECK_EQ(sim.assoc_rx, assocs + 1);        /* one association */
    KCHECK_EQ(sim.msg1_sent, msg1s + 1);        /* the AP never had to start over */
    KCHECK(WAIT_UNTIL(sim.keys_ready, 1000));   /* the AP took message 4 */
    KCHECK_EQ(sim.ignore_eapol_count, 0u);      /* the forged one was answered */
    /* (Which message 1 the keys came from is netk's to log; netk
     * --selftest checks that choice directly.) */

    /* Traffic flows under the keys of the real handshake. */
    int index = wifi_netdev_index();
    KCHECK(index >= 0);
    struct netdev *dev = netdev_at((size_t)index);
    KCHECK(WAIT_UNTIL(dev->ip.address == SIM_CLIENT, 10000));
    struct net_ping_result r;
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);

    sim.forge_before_msg3 = false;
    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/* K86, the station's side: when the driver restarts its firmware it says
 * the network was lost (wifi_hw_lost). In the middle of the handshake that
 * must start over at once - not wait six seconds and then blame the
 * password - and when connected, reconnect as after a deauthentication. */
KTEST_WITH_NETK(wifi_sim_ap_driver_restart_mid_handshake_reconnects)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK_EQ(wifi_scan(), 0);
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_SCANNING) &&
                      status_now().results >= 3, 3000));

    /* The AP doesn't hear message 2: the handshake waits... */
    sim.ignore_eapol = true;
    sim.forge_before_msg3 = false;
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_HANDSHAKE, 3000));
    /* ... the firmware restarts: lost at once, not "wrong password". */
    uint64_t start = timer_uptime_ms();
    sim.lose_now = true;
    KCHECK(WAIT_UNTIL(status_now().reason == NET_WIFI_FAIL_LOST, 2000));
    KCHECK(timer_uptime_ms() - start < 2000);
    KCHECK(status_now().reason != NET_WIFI_FAIL_PASSWORD);
    /* ... and it tries again by itself, and gets in. */
    sim.ignore_eapol = false;
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 8000));
    KCHECK(sim.keys_ready);

    /* Connected: lost, then connected again without being asked. */
    unsigned assocs = sim.assoc_rx;
    sim.lose_now = true;
    KCHECK(WAIT_UNTIL(status_now().state != NET_WIFI_CONNECTED, 2000));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED && sim.assoc_rx > assocs, 8000));

    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/* Owner, 30 December 2026: a connection that worked and was lost is tried
 * 5 times, then given up as a Disconnect is. Here the router's password
 * changes while the station is connected and it is sent away: 5 tries, each
 * refused, then "gave up", no more tries by itself; connecting again (with
 * the right password back) works. The 3 minutes between tries are 300 ms
 * here (wifi_test_set_reconnect_pause). */
KTEST_WITH_NETK(wifi_sim_ap_lost_network_gives_up_after_five_tries)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    wifi_test_set_reconnect_pause(300);
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK_EQ(wifi_scan(), 0);
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_SCANNING) &&
                      status_now().results >= 3, 3000));
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 8000));

    /* The router's password changes, and it sends us away. */
    uint8_t right[WPA_PMK_LEN];
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    memcpy(right, sim.pmk, sizeof right);
    wpa_passphrase_to_pmk("a new password", (const uint8_t *)"Kovalen-Test", 12, sim.pmk);
    unsigned auths = sim.auth_rx;
    deauth(WLAN_REASON_INACTIVITY);
    spin_unlock_irqrestore(&sim.lock, flags);

    KCHECK(WAIT_UNTIL(strstr(status_now().message, "gave up after 5 tries") != NULL, 40000));
    struct net_wifi_status st = status_now();
    KCHECK_EQ(st.state, NET_WIFI_DISCONNECTED);
    unsigned tries = sim.auth_rx - auths;
    KCHECK(tries >= 5 && tries <= 6);           /* a try may authenticate once more */
    /* No more tries by itself (auto-connect paused as by Disconnect). */
    unsigned after = sim.auth_rx;
    KCHECK(!WAIT_UNTIL(sim.auth_rx != after, 2000));

    /* The person connects again, the right password back: in. */
    flags = spin_lock_irqsave(&sim.lock);
    memcpy(sim.pmk, right, sizeof right);
    spin_unlock_irqrestore(&sim.lock, flags);
    memset(right, 0, sizeof right);
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 8000));

    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    wifi_test_set_reconnect_pause(0);
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/* netk ends in the middle of a handshake (a malformed frame crashed it,
 * say) after it sent message 2. The netk that comes back has lost its
 * nonces, so the AP's message 3 can't be answered: that is no verdict on
 * the password. The station must not say "wrong password" - which stops
 * it trying - but time out, try again, and get in once netk is back. */
KTEST_WITH_NETK(wifi_sim_ap_netk_ending_mid_handshake_is_not_a_wrong_password)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK_EQ(wifi_scan(), 0);
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_SCANNING) &&
                      status_now().results >= 3, 3000));

    /* The AP doesn't hear message 2, so the handshake waits after it. */
    unsigned sent = sim.eapol_tx;
    sim.ignore_eapol = true;
    sim.forge_before_msg3 = false;
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(sim.eapol_tx > sent, 3000));     /* netk answered message 1 */
    KCHECK_EQ(status_now().state, NET_WIFI_HANDSHAKE);

    struct process *netk = net_service_process();
    KCHECK(netk != NULL);
    if (netk != NULL) {
        KCHECK_EQ(process_kill(netk), 0);
        process_put(netk);
    }
    KCHECK(WAIT_UNTIL(!net_service_attached(), 2000));

    /* The deadline passes: a time-out, never "wrong password". */
    KCHECK(WAIT_UNTIL(status_now().reason == NET_WIFI_FAIL_TIMEOUT ||
                      status_now().reason == NET_WIFI_FAIL_PASSWORD, 9000));
    KCHECK_EQ(status_now().reason, NET_WIFI_FAIL_TIMEOUT);

    /* netk is back and the AP hears again: the station gets in by itself. */
    sim.ignore_eapol = false;
    KCHECK_EQ(net_service_test_begin(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 20000));
    KCHECK(sim.keys_ready);

    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/*
 * K1065: a deauthentication in the middle of the handshake, after netk
 * answered message 1, is no proof of a wrong password: anyone in radio
 * range can forge one (no PMF). Before K1065 the station said "wrong
 * password" and stopped trying; now reason 3 ("leaving") is a handshake
 * failure, tried again, and the station gets in by itself.
 */
KTEST_WITH_NETK(wifi_sim_ap_forged_deauth_mid_handshake_is_not_a_wrong_password)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK_EQ(wifi_scan(), 0);
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_SCANNING) &&
                      status_now().results >= 3, 3000));

    /* The AP doesn't hear message 2; the "attacker" deauthenticates the
     * station, in the AP's name, while it waits for message 3. */
    unsigned sent = sim.eapol_tx;
    sim.ignore_eapol = true;
    sim.forge_before_msg3 = false;
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(sim.eapol_tx > sent, 3000));     /* netk answered message 1 */
    KCHECK_EQ(status_now().state, NET_WIFI_HANDSHAKE);
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    deauth(WLAN_REASON_DEAUTH_LEAVING);
    spin_unlock_irqrestore(&sim.lock, flags);
    bool failed = WAIT_UNTIL(status_now().reason == NET_WIFI_FAIL_HANDSHAKE ||
                             status_now().reason == NET_WIFI_FAIL_PASSWORD, 3000);
    struct net_wifi_status after = status_now();

    /* The attacker stops; the station tries again and gets in. */
    sim.ignore_eapol = false;
    bool back = WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 8000);
    bool keys = sim.keys_ready;

    /* (Cleaned up before the checks: a failed one must not leave the
     * simulated card for the next tests.) */
    wifi_disconnect();
    WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000);
    wifi_detach(&sim.hw);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
    KCHECK(failed);
    KCHECK_EQ(after.reason, NET_WIFI_FAIL_HANDSHAKE);
    KCHECK(strstr(after.message, "password") == NULL);
    KCHECK(back);
    KCHECK(keys);
    KCHECK(!wifi_present());
}

/*
 * K1065: an impostor with the network's name and a louder signal (it
 * knows no password: message 1, then silence). The station picks it
 * first, its handshake runs out - and that must not end in "wrong
 * password": the impostor is passed over and the real AP is joined, on
 * the station's own retry, with no word from the person.
 */
KTEST_WITH_NETK(wifi_sim_ap_impostor_is_passed_over_for_the_real_ap)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    sim.impostor_on = true;
    sim.ignore_eapol = false;
    sim.forge_before_msg3 = false;
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK_EQ(wifi_scan(), 0);
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_SCANNING) &&
                      status_now().results >= SIM_APS, 3000));

    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    /* The louder one first: netk answers its message 1. */
    KCHECK(WAIT_UNTIL(sim.impostor_msg2 > 0, 3000));
    /* Until connected, never "wrong password" (checked every 10 ms). */
    bool said_password = false, connected = false;
    uint64_t end = timer_uptime_ms() + 20000;
    while (timer_uptime_ms() < end) {
        struct net_wifi_status st = status_now();
        if (st.reason == NET_WIFI_FAIL_PASSWORD)
            said_password = true;
        if (st.state == NET_WIFI_CONNECTED) {
            connected = true;
            break;
        }
        thread_sleep_ms(10);
    }
    int joined = sim.joined;
    bool real_bssid = memcmp(status_now().bssid, ap_bssid[0], 6) == 0;
    bool keys = sim.keys_ready;

    /* (Cleaned up before the checks, as above.) */
    wifi_disconnect();
    WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000);
    sim.impostor_on = false;
    wifi_detach(&sim.hw);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
    KCHECK(!said_password);
    KCHECK(connected);
    KCHECK_EQ(joined, 0);                               /* the real one */
    KCHECK(real_bssid);
    KCHECK(keys);
    KCHECK(!wifi_present());
}

/*
 * K1071: beacons that name the AP we are joined to but are not its own -
 * anyone in radio range can send them - change nothing in its scan entry
 * (name, security, signal, channel), and a flood of beacons from made-up
 * BSSIDs does not push its entry out of the full list. The real AP's
 * beacons are held back meanwhile (beacons_off), so a forged change would
 * stay visible instead of being overwritten 100 ms later.
 */
static bool entry_of(const uint8_t bssid[6], struct net_wifi_bss *out)
{
    struct net_wifi_bss *list = kcalloc(NET_WIFI_RESULTS_MAX, sizeof *list);
    if (list == NULL)
        return false;
    size_t n = wifi_results(list, NET_WIFI_RESULTS_MAX);
    bool found = false;
    for (size_t i = 0; i < n && !found; i++)
        if (memcmp(list[i].bssid, bssid, 6) == 0) {
            *out = list[i];
            found = true;
        }
    kfree(list);
    return found;
}

static bool entry_is_the_real_ap(void)
{
    struct net_wifi_bss e;
    return entry_of(ap_bssid[0], &e) && e.ssid_len == strlen(ap_ssid[0]) &&
           memcmp(e.ssid, ap_ssid[0], e.ssid_len) == 0 &&
           e.security == NET_WIFI_SEC_WPA2_PSK && e.channel == ap_channel[0] &&
           e.signal_dbm == ap_signal[0];
}

static void forged_beacons_body(struct ktest_context *ktest_ctx)
{
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK_EQ(wifi_scan(), 0);
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_SCANNING) &&
                      status_now().results >= 3, 3000));
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED && sim.keys_ready, 8000));
    sim.beacons_off = true;
    thread_sleep_ms(150);                       /* (one may be in the air) */
    KCHECK(entry_is_the_real_ap());
    uint64_t forged = wifi_test_forged_beacons();
    static const uint8_t stranger[6] = { 0x02, 0xEE, 0xEE, 0xEE, 0xEE, 0x01 };
    uint8_t f[300];
    size_t n;
    const size_t ssid_at = WLAN_HDR_LEN + 12 + 2;

    /* Our BSSID, another name (same length). */
    n = beacon(0, WLAN_MGMT_BEACON, NULL, f);
    memcpy(f + ssid_at, "Kovalen-Evil", 12);
    wifi_hw_rx(&sim.hw, f, n, ap_signal[0], ap_channel[0]);
    /* Our BSSID and name, but open (no RSN element, no privacy bit):
     * what a downgrade would look like. */
    n = beacon(0, WLAN_MGMT_BEACON, NULL, f) - sizeof rsn_psk;
    le16_put(f + WLAN_HDR_LEN + 10, WLAN_CAP_ESS);
    wifi_hw_rx(&sim.hw, f, n, ap_signal[0], ap_channel[0]);
    /* Everything ours, but sent by another station, louder. */
    n = beacon(0, WLAN_MGMT_BEACON, NULL, f);
    memcpy(f + 10, stranger, 6);
    wifi_hw_rx(&sim.hw, f, n, -20, ap_channel[0]);
    /* Everything ours, on another channel (its DS element says 11). */
    n = beacon(0, WLAN_MGMT_BEACON, NULL, f);
    for (size_t i = WLAN_HDR_LEN + 12; i + 2 < n; i += 2 + f[i + 1])
        if (f[i] == WLAN_EID_DS_PARAMS)
            f[i + 2] = 11;
    wifi_hw_rx(&sim.hw, f, n, ap_signal[0], 11);
    /* Then a beacon of a network of its own: once it is listed, the four
     * before it were looked at (the frames are taken in order). */
    static const uint8_t sentinel[6] = { 0x02, 0xCC, 0xCC, 0xCC, 0xCC, 0x01 };
    n = beacon(1, WLAN_MGMT_BEACON, NULL, f);
    memcpy(f + 10, sentinel, 6);
    memcpy(f + 16, sentinel, 6);
    wifi_hw_rx(&sim.hw, f, n, -70, ap_channel[1]);
    struct net_wifi_bss e;
    KCHECK(WAIT_UNTIL(entry_of(sentinel, &e), 2000));
    KCHECK(entry_is_the_real_ap());
    KCHECK_EQ(status_now().signal_dbm, ap_signal[0]);
    KCHECK_EQ(status_now().state, NET_WIFI_CONNECTED);
    KCHECK_EQ(wifi_test_forged_beacons(), forged + 4);

    /* A flood from NET_WIFI_RESULTS_MAX + 12 made-up BSSIDs, louder than
     * ours: the list fills and turns over, our AP's entry stays. */
    uint8_t last[6] = { 0 };
    uint64_t dropped = wifi_test_rx_dropped();
    for (unsigned i = 0; i < NET_WIFI_RESULTS_MAX + 12; i++) {
        n = beacon(1, WLAN_MGMT_BEACON, NULL, f);
        uint8_t made_up[6] = { 0x02, 0xBB, 0x00, 0x00, (uint8_t)(i >> 8), (uint8_t)i };
        memcpy(f + 10, made_up, 6);
        memcpy(f + 16, made_up, 6);
        memcpy(last, made_up, 6);
        wifi_hw_rx(&sim.hw, f, n, -30, ap_channel[1]);
        if (i % 16 == 15)
            thread_sleep_ms(30);                /* (the ring holds 64) */
    }
    KCHECK(WAIT_UNTIL(entry_of(last, &e), 2000));
    KCHECK(entry_is_the_real_ap());
    KCHECK_EQ(wifi_test_rx_dropped(), dropped);   /* (every one was looked at) */
    sim.beacons_off = false;
    /* The real AP's own beacons are still believed. */
    KCHECK(WAIT_UNTIL(entry_is_the_real_ap(), 1000));
    KCHECK_EQ(status_now().state, NET_WIFI_CONNECTED);
}

KTEST_WITH_NETK(wifi_sim_ap_forged_beacons_leave_the_joined_aps_entry)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    forged_beacons_body(ktest_ctx);
    sim.beacons_off = false;
    wifi_disconnect();
    WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000);
    wifi_detach(&sim.hw);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
    KCHECK(!wifi_present());
}

/*
 * K1065, fresh review: a really wrong password on a network of two APs
 * (the impostor stands in for the second: it rejects every handshake, by
 * its silence). A first attempt counts the strikes for the network, so
 * the louder AP's silence and then the other AP's rejection of our MIC
 * read as "wrong password". Before, counted per AP, each AP passed over
 * to started the count again, and the first attempt's two retries ran
 * out on "did not finish the key handshake".
 */
KTEST_WITH_NETK(wifi_sim_ap_wrong_password_on_two_aps_says_wrong_password)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    sim.impostor_on = true;
    sim.ignore_eapol = false;
    sim.forge_before_msg3 = false;
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK_EQ(wifi_scan(), 0);
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_SCANNING) &&
                      status_now().results >= SIM_APS, 3000));

    unsigned impostor = sim.impostor_msg2, mic = sim.mic_failures;
    KCHECK(connect_by_name("Kovalen-Test", "not the password", false));
    /* Both APs tried (each a strike), then the verdict. The time: the
     * impostor's HANDSHAKE_MS of silence, a 1 s pause, the real AP's
     * rejection; 25 s leaves room for the old count's third attempt. */
    bool verdict = WAIT_UNTIL(status_now().reason == NET_WIFI_FAIL_PASSWORD ||
                              (status_now().state == NET_WIFI_DISCONNECTED &&
                               (status_now().flags & NET_WIFI_FLAG_FAILED) &&
                               status_now().reason == NET_WIFI_FAIL_HANDSHAKE &&
                               strstr(status_now().message, "did not finish") != NULL &&
                               sim.impostor_msg2 >= impostor + 2), 25000);
    struct net_wifi_status st = status_now();
    bool tried_both = sim.impostor_msg2 > impostor && sim.mic_failures > mic;
    /* No more tries by itself after the verdict. */
    unsigned auths = sim.auth_rx;
    bool quiet = !WAIT_UNTIL(sim.auth_rx != auths, 4000);

    /* (Cleaned up before the checks, as above.) */
    wifi_disconnect();
    WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000);
    sim.impostor_on = false;
    wifi_detach(&sim.hw);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
    KCHECK(verdict);
    KCHECK_EQ(st.reason, NET_WIFI_FAIL_PASSWORD);
    KCHECK(strstr(st.message, "did not accept the password") != NULL);
    KCHECK(tried_both);
    KCHECK(quiet);
    KCHECK(!wifi_present());
}

/*
 * CCMP's packet number never wraps (wpa_crypto.h; wifi.c, renew_keys).
 * The station's last numbers under a key are 2^48 - 2 and 2^48 - 1, with
 * new keys fetched (by connecting again) as soon as the end is near; a
 * frame past the end is never sent - it would go out as PN 0, reusing
 * CCM's key stream. The AP checks that every PN it gets goes up.
 */
KTEST_WITH_NETK(wifi_sim_ap_packet_numbers_end_in_new_keys)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED && sim.keys_ready, 8000));
    int index = wifi_netdev_index();
    KCHECK(index >= 0);
    struct netdev *dev = netdev_at((size_t)index);
    KCHECK(WAIT_UNTIL(dev->ip.address == SIM_CLIENT, 10000));
    struct net_ping_result r;
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);
    sim.sta_pn_replays = 0;

    /* Near the end: 2^48 - 3 used. The next frames get 2^48 - 2 (and
     * maybe 2^48 - 1); the station then joins again for new keys. */
    unsigned assocs = sim.assoc_rx;
    sim.max_sta_pn = 0;
    wifi_test_set_tx_pn(CCMP_PN_MAX - 2);
    thread_sleep_ms(50);                /* (the wifi thread takes it) */
    (void)net_ping(SIM_GATEWAY, 1000, &r);      /* may be cut short by the rejoin */
    KCHECK(WAIT_UNTIL(sim.assoc_rx > assocs && status_now().state == NET_WIFI_CONNECTED &&
                      sim.keys_ready, 10000));
    KCHECK(sim.max_sta_pn >= CCMP_PN_MAX - 1);  /* the high numbers did go out */
    KCHECK(sim.max_sta_pn <= CCMP_PN_MAX);
    KCHECK(WAIT_UNTIL(dev->ip.address == SIM_CLIENT, 10000));
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);
    KCHECK(sim.last_sta_pn < 1000);             /* new keys, counting from 1 */
    KCHECK_EQ(status_now().reason, NET_WIFI_FAIL_NONE);     /* not a failure */

    /* At the end itself: 2^48 - 1 used. Nothing more is sent under the
     * key - the next frame is dropped, not sent as PN 2^48 (that is, 0) -
     * and the station joins again. */
    assocs = sim.assoc_rx;
    sim.max_sta_pn = 0;
    uint64_t dropped = dev->tx_dropped;
    wifi_test_set_tx_pn(CCMP_PN_MAX);
    thread_sleep_ms(50);
    (void)net_ping(SIM_GATEWAY, 1000, &r);
    KCHECK(WAIT_UNTIL(sim.assoc_rx > assocs && status_now().state == NET_WIFI_CONNECTED &&
                      sim.keys_ready, 10000));
    KCHECK(dev->tx_dropped > dropped);
    KCHECK(sim.max_sta_pn < 1000);              /* nothing under the old key */
    KCHECK(WAIT_UNTIL(dev->ip.address == SIM_CLIENT, 10000));
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);
    KCHECK_EQ(sim.sta_pn_replays, 0u);          /* every PN the AP saw went up */

    char *text = kmalloc(WIFI_LOG_SIZE + 1);
    KCHECK(text != NULL);
    if (text != NULL) {
        wifi_log_text(text, WIFI_LOG_SIZE + 1);
        KCHECK(strstr(text, "packet numbers are nearly used up") != NULL);
        kfree(text);
    }

    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/*
 * netk killed again and again while Wi-Fi is connected - and in the
 * middle of a DHCP renewal (the router holds netk's request unanswered,
 * netk is killed, then the answer is let through with nobody to take
 * it). Each time: the connection stays up with the kernel's keys (a ping
 * goes through while no netk runs), the new netk takes over the address
 * (same address, renewed lease) and the keys (it answers a group key
 * handshake with the KCK and KEK the kernel kept, and a broadcast under
 * the new group key reaches the stack). Afterwards the kernel has every
 * page and heap object back: nothing leaks per netk.
 */
static bool group_key_works(void)
{
    unsigned group = sim.group_msg2_rx, replies = sim.arp_replies_seen;
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    ap_rekey();
    spin_unlock_irqrestore(&sim.lock, flags);
    if (!WAIT_UNTIL(sim.group_msg2_rx > group, 3000))
        return false;
    uint8_t arp[28];
    put_be16(arp, 1);
    put_be16(arp + 2, ETHERTYPE_IPV4);
    arp[4] = 6;
    arp[5] = 4;
    put_be16(arp + 6, 1);
    memcpy(arp + 8, router_mac, 6);
    put_be32(arp + 14, SIM_GATEWAY);
    memset(arp + 18, 0, 6);
    put_be32(arp + 24, SIM_CLIENT);
    static const uint8_t broadcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    flags = spin_lock_irqsave(&sim.lock);
    ap_data(broadcast, router_mac, ETHERTYPE_ARP, arp, 28, false);
    spin_unlock_irqrestore(&sim.lock, flags);
    return WAIT_UNTIL(sim.arp_replies_seen > replies, 3000);
}

static bool kill_netk(void)
{
    struct process *netk = net_service_process();
    if (netk == NULL)
        return false;
    int err = process_kill(netk);
    process_put(netk);
    return err == 0 && WAIT_UNTIL(!net_service_attached(), 3000);
}

/* One round: netk killed (twice, the second time mid-renewal, when
 * `mid_renewal`), then running again with the address and keys right. */
static void netk_round(struct ktest_context *ktest_ctx, struct netdev *dev, bool mid_renewal)
{
    uint64_t lease_end = dev->ip.lease_end_ms;
    struct net_ping_result r;
    KCHECK(kill_netk());
    /* No netk: the connection and the address stay; the keys are the
     * kernel's, so traffic flows. */
    thread_sleep_ms(100);
    KCHECK_EQ(status_now().state, NET_WIFI_CONNECTED);
    KCHECK_EQ(dev->ip.address, SIM_CLIENT);
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);
    if (mid_renewal) {
        /* The next netk asks for its address again; the request is held
         * "in flight" and netk is killed before the answer. */
        unsigned held = sim.dhcp_held;
        sim.dhcp_hold = true;
        KCHECK_EQ(net_service_test_begin(), 0);
        KCHECK(WAIT_UNTIL(sim.dhcp_held > held, 10000));
        KCHECK(kill_netk());
        sim.dhcp_hold = false;
        /* The held request is never answered (the router dropped it);
         * the half-done renewal leaves the address and lease as they were. */
        KCHECK_EQ(dev->ip.address, SIM_CLIENT);
        KCHECK_EQ(dev->ip.lease_end_ms, lease_end);
        KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);
    }
    KCHECK_EQ(net_service_test_begin(), 0);
    /* The new netk renews: the same address, a new lease. */
    KCHECK(WAIT_UNTIL(dev->ip.lease_end_ms != lease_end, 15000));
    KCHECK_EQ(dev->ip.address, SIM_CLIENT);
    KCHECK_EQ(dev->ip.gateway, SIM_GATEWAY);
    /* ... and has the keys: the pairwise one (a ping), and the group
     * key handshake answered with the kept KCK/KEK. */
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);
    KCHECK(group_key_works());
    KCHECK_EQ(status_now().state, NET_WIFI_CONNECTED);
}

KTEST_WITH_NETK(wifi_sim_ap_netk_killed_while_connected_and_renewing)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    sim.dhcp_hold = false;
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED && sim.keys_ready, 8000));
    int index = wifi_netdev_index();
    KCHECK(index >= 0);
    struct netdev *dev = netdev_at((size_t)index);
    KCHECK(WAIT_UNTIL(dev->ip.address == SIM_CLIENT, 10000));
    unsigned assocs = sim.assoc_rx;

    /* A first round: what any netk restart leaves behind for good (first
     * use of a path) is in the "before". */
    netk_round(ktest_ctx, dev, true);
    struct mem_snapshot idle, before, after;
    mem_snapshot_now(&idle);
    KCHECK(mem_settle(idle.threads, 10000, &before));

    for (int round = 0; round < 4; round++)
        netk_round(ktest_ctx, dev, round % 2 == 1);

    KCHECK(mem_settle_like_apart_from_disk_cache(&before, 10000, &after));
    KCHECK(after.threads <= before.threads);
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&after), mem_heap_apart_from_disk_cache(&before));
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before));
    KCHECK_EQ(sim.assoc_rx, assocs);    /* never disconnected meanwhile */

    sim.dhcp_hold = false;
    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/*
 * Power saving while connected (K399): switched on once the connection
 * is up (keys in), off before leaving; the setting (NET_WIFI_POWER_SAVE)
 * switches it at once, is kept in the file ("powersave off") and read
 * back; a driver that refuses leaves the radio awake and the connection
 * working. With the boot option wifips=off it is never switched on, and
 * asking for it is refused. Traffic flows either way.
 */
static bool store_contains(const char *text);

KTEST_WITH_NETK(wifi_sim_ap_power_save_follows_connection_and_setting)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    sim.ps_leave_dozing = 0;
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED && sim.keys_ready, 8000));
    int index = wifi_netdev_index();
    KCHECK(index >= 0);
    struct netdev *dev = netdev_at((size_t)index);
    KCHECK(WAIT_UNTIL(dev->ip.address == SIM_CLIENT, 10000));
    struct net_ping_result r;

    if (boot_cmdline_has("wifips=off")) {
        kprintf("      (wifips=off: checking that power saving stays off)\n");
        KCHECK(!sim.ps_on);
        KCHECK(status_now().flags & NET_WIFI_FLAG_POWER_SAVE_OFF);
        KCHECK(!(status_now().flags & NET_WIFI_FLAG_POWER_SAVE));
        KCHECK_EQ(wifi_set_power_save(true), -EBUSY);
        KCHECK_EQ(wifi_set_power_save(false), 0);
        thread_sleep_ms(200);
        KCHECK(!sim.ps_on);
        KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);
        goto out;
    }

    /* Connected: dozing allowed, and said in the status. */
    KCHECK(WAIT_UNTIL(sim.ps_on && (status_now().flags & NET_WIFI_FLAG_POWER_SAVE), 2000));
    KCHECK(!(status_now().flags & NET_WIFI_FLAG_POWER_SAVE_OFF));
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);

    /* Switched off: at once, written down. */
    KCHECK_EQ(wifi_set_power_save(false), 0);
    KCHECK(WAIT_UNTIL(!sim.ps_on && (status_now().flags & NET_WIFI_FLAG_POWER_SAVE_OFF) &&
                      !(status_now().flags & NET_WIFI_FLAG_POWER_SAVE), 2000));
    KCHECK(WAIT_UNTIL(store_contains("\npowersave off\n"), 8000));
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);

    /* Read back after a "restart" (everything forgotten, the file read):
     * still off, and a new connection does not switch it on. */
    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    wifi_set_store_path(SIM_STORE);
    KCHECK(WAIT_UNTIL(status_now().flags & NET_WIFI_FLAG_POWER_SAVE_OFF, 8000));
    unsigned calls = sim.ps_calls;
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED && sim.keys_ready, 8000));
    thread_sleep_ms(200);
    KCHECK(!sim.ps_on);
    KCHECK_EQ(sim.ps_calls, calls);

    /* On again: at once; the line goes from the file. */
    KCHECK_EQ(wifi_set_power_save(true), 0);
    KCHECK(WAIT_UNTIL(sim.ps_on && (status_now().flags & NET_WIFI_FLAG_POWER_SAVE), 2000));
    KCHECK(WAIT_UNTIL(!store_contains("\npowersave off\n"), 8000));

    /* Leaving wakes the radio first; the next connection dozes again. */
    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK(!sim.ps_on);
    KCHECK_EQ(sim.ps_leave_dozing, 0u);
    KCHECK(!(status_now().flags & NET_WIFI_FLAG_POWER_SAVE));

    /* A driver that refuses: the connection works, awake, and says so. */
    sim.ps_fail = true;
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED && sim.keys_ready, 8000));
    KCHECK(WAIT_UNTIL(dev->ip.address == SIM_CLIENT, 10000));
    KCHECK(!sim.ps_on);
    KCHECK(!(status_now().flags & NET_WIFI_FLAG_POWER_SAVE));
    KCHECK_EQ(net_ping(SIM_GATEWAY, 3000, &r), 0);
    char *text = kmalloc(WIFI_LOG_SIZE + 1);
    KCHECK(text != NULL);
    if (text != NULL) {
        wifi_log_text(text, WIFI_LOG_SIZE + 1);
        KCHECK(strstr(text, "could not switch power saving on") != NULL);
        kfree(text);
    }
    sim.ps_fail = false;

out:
    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    KCHECK_EQ(wifi_set_power_save(true), -ENODEV);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/* Saved networks: which one is joined by itself (NET_WIFI_KNOWN_SET). Of
 * those in range the highest priority wins, the stronger signal between
 * equals; one marked "only when asked" is never joined by itself; a
 * "Disconnect" is not undone by itself. The choices are kept in the file
 * (root only) and read back. */
static bool set_known(const char *ssid, bool no_auto, unsigned priority)
{
    return wifi_known_set((const uint8_t *)ssid, strlen(ssid),
                          (no_auto ? NET_WIFI_KNOWN_NO_AUTO : 0) |
                          priority << NET_WIFI_KNOWN_PRIORITY_SHIFT) == 0;
}

/* Radio off and on (it then looks for saved networks at once); true if it
 * joined `ssid` by itself. */
static bool radio_cycle_joins(const char *ssid)
{
    if (wifi_enable(false) != 0 ||
        !WAIT_UNTIL(status_now().state == NET_WIFI_OFF, 3000) || wifi_enable(true) != 0)
        return false;
    if (!WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 8000))
        return false;
    return strcmp(status_now().ssid, ssid) == 0;
}

static bool store_contains(const char *text)
{
    void *data = NULL;
    size_t size = 0;
    if (vfs_read_whole(SIM_STORE, 8192, &data, &size) < 0)
        return false;
    char *copy = kmalloc(size + 1);
    bool found = false;
    if (copy != NULL) {
        memcpy(copy, data, size);
        copy[size] = '\0';
        found = strstr(copy, text) != NULL;
        kfree(copy);
    }
    kfree(data);
    return found;
}

KTEST_WITH_NETK(wifi_sim_ap_saved_networks_priority_and_auto_join)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));

    /* Save both: the WPA2 one (-48 dBm) and the open one (-63 dBm). */
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, true));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 5000));
    KCHECK(connect_by_name("Kovalen-Open", "", true));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED &&
                      strcmp(status_now().ssid, "Kovalen-Open") == 0, 5000));
    struct net_wifi_known known[4];
    KCHECK(WAIT_UNTIL(wifi_known(known, 4) == 2, 2000));
    KCHECK_EQ(NET_WIFI_KNOWN_PRIORITY(known[0].flags), NET_WIFI_PRIORITY_DEFAULT);
    KCHECK(!(known[0].flags & NET_WIFI_KNOWN_NO_AUTO));

    /* Asked to disconnect: it stays so (no joining by itself). */
    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));

    /* Equal priorities: the stronger one. */
    KCHECK(radio_cycle_joins("Kovalen-Test"));
    /* The open one first. */
    KCHECK(set_known("Kovalen-Open", false, 12));
    KCHECK(radio_cycle_joins("Kovalen-Open"));
    /* ... but only when asked: the other one again. */
    KCHECK(set_known("Kovalen-Open", true, 12));
    KCHECK(radio_cycle_joins("Kovalen-Test"));
    /* Neither by itself: it stays unconnected. */
    KCHECK(set_known("Kovalen-Test", true, 3));
    KCHECK_EQ(wifi_enable(false), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_OFF, 3000));
    KCHECK_EQ(wifi_enable(true), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    thread_sleep_ms(2500);
    KCHECK_EQ(status_now().state, NET_WIFI_DISCONNECTED);
    /* Asked to: joined (with the saved key), and the choices stay. */
    KCHECK(connect_by_name("Kovalen-Test", "", true));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 5000));

    /* What a program sees, and what is refused. */
    KCHECK_EQ(wifi_known(known, 4), 2);
    for (int i = 0; i < 2; i++) {
        KCHECK(known[i].flags & NET_WIFI_KNOWN_NO_AUTO);
        bool open = strcmp(known[i].ssid, "Kovalen-Open") == 0;
        KCHECK_EQ(NET_WIFI_KNOWN_PRIORITY(known[i].flags), open ? 12u : 3u);
        KCHECK_EQ((known[i].flags & NET_WIFI_KNOWN_OPEN) != 0, open);
    }
    KCHECK_EQ(wifi_known_set((const uint8_t *)"Nobody-Here", 11, 0), -ENOENT);
    KCHECK_EQ(wifi_known_set((const uint8_t *)"Kovalen-Test", 12, 1u << 20), -EINVAL);
    KCHECK_EQ(wifi_known_set((const uint8_t *)"Kovalen-Test", 0, 0), -EINVAL);

    /* The Settings app's Wi-Fi page, drawn with this adapter connected and
     * both networks saved: its self-test checks that the page draws every
     * setting its search names (and the rest of its model). */
    const char *settings_argv[] = { "settings", "--selftest" };
    struct cred root = CRED_ROOT;
    struct process *app;
    KCHECK_EQ(process_spawn_as("settings", settings_argv, 2, NULL, "/", 0, &root, &app), 0);
    int app_code = -1;
    process_wait(app, &app_code, false, WAIT_FOREVER);
    process_release(app);
    KCHECK_EQ(app_code, 0);

    /* In the file (still only root's, still no passphrase), and read back. */
    KCHECK(WAIT_UNTIL(store_contains(" noauto prio=12") && store_contains(" noauto prio=3"),
                      8000));
    KCHECK(!store_contains(SIM_PASSPHRASE));
    struct file_info info;
    KCHECK_EQ(vfs_stat(SIM_STORE, &info), 0);
    KCHECK_EQ(info.mode & 077, 0);
    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    wifi_set_store_path(SIM_STORE);                 /* forget them; read the file again */
    KCHECK(WAIT_UNTIL(wifi_known(known, 4) == 2, 8000));
    for (int i = 0; i < 2; i++) {
        bool open = strcmp(known[i].ssid, "Kovalen-Open") == 0;
        KCHECK(known[i].flags & NET_WIFI_KNOWN_NO_AUTO);
        KCHECK_EQ(NET_WIFI_KNOWN_PRIORITY(known[i].flags), open ? 12u : 3u);
    }
    /* Back to joining by itself. */
    KCHECK(set_known("Kovalen-Test", false, 8));
    KCHECK(radio_cycle_joins("Kovalen-Test"));

    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK_EQ(wifi_forget((const uint8_t *)"Kovalen-Test", 12), 0);
    KCHECK_EQ(wifi_forget((const uint8_t *)"Kovalen-Open", 12), 0);
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/* K151: the radio switch is a system-wide setting, kept in the same
 * root-only file. Switched off, then a restart (the card goes, everything
 * the station remembered is dropped, the card comes back and the file is
 * read again, as at boot): the radio comes back off and joins nothing,
 * though a saved network that is joined by itself is in range. */
KTEST_WITH_NETK(wifi_sim_ap_radio_off_is_kept_across_a_restart)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, true));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 5000));
    KCHECK(WAIT_UNTIL(store_has_a_network(), 8000));

    /* Off: written down (the radio is off, the file still is). */
    KCHECK_EQ(wifi_enable(false), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_OFF, 3000));
    KCHECK(WAIT_UNTIL(store_contains("\nradio off\n"), 8000));

    /* The restart. */
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    wifi_set_store_path(SIM_STORE);             /* forget all; read the file again */
    unsigned assocs = sim.assoc_rx, auths = sim.auth_rx;
    KCHECK(sim_attach(false));
    struct net_wifi_known known[4];
    KCHECK(WAIT_UNTIL(wifi_known(known, 4) == 1, 8000));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_OFF, 3000));
    thread_sleep_ms(2500);                      /* an auto-join would have begun */
    KCHECK_EQ(status_now().state, NET_WIFI_OFF);
    KCHECK_EQ(sim.auth_rx, auths);
    KCHECK_EQ(sim.assoc_rx, assocs);
    KCHECK_EQ(wifi_scan(), -ENETDOWN);

    /* On again: kept too (the line goes), and the saved network is joined. */
    KCHECK_EQ(wifi_enable(true), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED &&
                      strcmp(status_now().ssid, "Kovalen-Test") == 0, 8000));
    KCHECK(WAIT_UNTIL(!store_contains("\nradio off\n"), 8000));
    KCHECK(store_has_a_network());
    struct file_info info;
    KCHECK_EQ(vfs_stat(SIM_STORE, &info), 0);
    KCHECK_EQ(info.mode & 077, 0);

    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK_EQ(wifi_forget((const uint8_t *)"Kovalen-Test", 12), 0);
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/* Is the station's network device's link up? */
static bool wlan_link_up(void)
{
    int index = wifi_netdev_index();
    struct netdev *dev = index >= 0 ? netdev_at((size_t)index) : NULL;
    return dev != NULL && dev->link_up;
}

static bool switched_off_shown(void)
{
    struct net_wifi_status s = status_now();
    return s.state == NET_WIFI_OFF && (s.flags & NET_WIFI_FLAG_RFKILL) &&
           !(s.flags & NET_WIFI_FLAG_FAILED) && strstr(s.message, "switched off") != NULL;
}

/*
 * K1194 (audit 10 drivers): the hardware radio switch (RF-kill) was only
 * logged - the station went on scanning and joining with the radio off.
 * Now, switched off while connected: the device is stopped, the link
 * goes down, nothing is sent to the AP (the radio can't), the status says
 * why (NET_WIFI_OFF with NET_WIFI_FLAG_RFKILL), scans and connects are
 * refused as for a radio switched off, nothing is joined, and the saved
 * switch is not touched. Switched on (seen by asking the driver): the
 * device starts again and the network is joined again by itself. A
 * start the switch refuses is no device problem; and a radio the person
 * switched off meanwhile stays off when the switch comes on.
 */
KTEST_WITH_NETK(wifi_sim_ap_radio_switch_off_stops_and_resumes)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    sim.switch_off = false;
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, true));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 5000));
    KCHECK(WAIT_UNTIL(store_has_a_network(), 8000));
    KCHECK(WAIT_UNTIL(wlan_link_up(), 2000));

    /* Off, as the card's interrupt says it - with a program's frame
     * handed over just then: not sent (F5: the station acts on the report
     * before its round sends anything). */
    unsigned deauths = sim.deauth_rx;
    sim.tx_while_off = 0;
    sim.frame_on_report = true;
    sim.switch_off = true;
    sim.switch_report = true;
    KCHECK(WAIT_UNTIL(switched_off_shown(), 3000));
    KCHECK(!sim.frame_on_report);               /* (the frame was handed over) */
    KCHECK_EQ(sim.tx_while_off, 0u);
    KCHECK(WAIT_UNTIL(!wlan_link_up(), 2000));
    KCHECK(!sim.started);                       /* the device stopped   */
    KCHECK_EQ(sim.deauth_rx, deauths);          /* nothing went out     */
    KCHECK_EQ(wifi_scan(), -ENETDOWN);
    KCHECK_EQ(wifi_connect((const uint8_t *)"Kovalen-Test", 12, NULL, false), -ENETDOWN);
    unsigned auths = sim.auth_rx;
    thread_sleep_ms(1500);                      /* a reconnect would have begun */
    KCHECK(switched_off_shown());
    KCHECK_EQ(sim.auth_rx, auths);
    KCHECK(!store_contains("\nradio off\n"));  /* the person's switch: as it was */

    /* On: noticed by asking the driver (its interrupt is off with it). */
    sim.switch_off = false;
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 8000));
    KCHECK(!(status_now().flags & NET_WIFI_FLAG_RFKILL));
    KCHECK(WAIT_UNTIL(wlan_link_up(), 3000));

    /* A start the switch refuses: off by the switch, no device problem;
     * the saved network is joined once it is on. */
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    wifi_set_store_path(SIM_STORE);
    sim.switch_off = true;
    unsigned starts = sim.starts;
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(switched_off_shown(), 3000));
    KCHECK(sim.starts > starts);
    KCHECK(!(status_now().flags & NET_WIFI_FLAG_FIRMWARE_MISSING));
    sim.switch_off = false;
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 8000));

    /* The person switches the radio off while the switch is off: it stays
     * off when the switch comes on, until they switch it on. */
    sim.switch_off = true;
    sim.switch_report = true;
    KCHECK(WAIT_UNTIL(switched_off_shown(), 3000));
    KCHECK_EQ(wifi_enable(false), 0);
    sim.switch_off = false;
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_RFKILL), 3000));
    thread_sleep_ms(1000);
    KCHECK_EQ(status_now().state, NET_WIFI_OFF);
    KCHECK(!sim.started);
    KCHECK_EQ(wifi_enable(true), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED, 8000));

    /* Disconnect asked while the switch is off: nothing is joined when it
     * comes on. */
    sim.switch_off = true;
    sim.switch_report = true;
    KCHECK(WAIT_UNTIL(switched_off_shown(), 3000));
    KCHECK_EQ(wifi_disconnect(), 0);
    auths = sim.auth_rx;
    sim.switch_off = false;
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    thread_sleep_ms(1500);
    KCHECK_EQ(status_now().state, NET_WIFI_DISCONNECTED);
    KCHECK_EQ(sim.auth_rx, auths);

    /* F4: the radio switched on by the person while the switch is off
     * unnoticed (the card stopped: no interrupt) - the start is refused,
     * the driver says it can't start; then left off by the person while
     * the switch is off. When the switch comes on: off, as chosen - not
     * "unavailable" with the driver's stale reason. */
    KCHECK_EQ(wifi_enable(false), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_OFF, 3000));
    sim.switch_off = true;                      /* no report: the card is off */
    KCHECK_EQ(wifi_enable(true), 0);
    KCHECK(WAIT_UNTIL(switched_off_shown(), 3000));
    KCHECK_EQ(wifi_enable(false), 0);
    sim.switch_off = false;
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_RFKILL), 3000));
    thread_sleep_ms(500);
    KCHECK_EQ(status_now().state, NET_WIFI_OFF);
    KCHECK_EQ(wifi_scan(), -ENETDOWN);
    KCHECK_EQ(wifi_enable(true), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 5000));

    /* F7: the switch off at attach, the radio left off (saved): when the
     * switch comes on the card is NOT started (nor the radio brought up
     * against the person's choice); it starts when they switch it on. */
    KCHECK_EQ(wifi_enable(false), 0);
    KCHECK(WAIT_UNTIL(store_contains("\nradio off\n"), 5000));
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    wifi_set_store_path(SIM_STORE);
    sim.switch_off = true;
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(switched_off_shown(), 3000));
    static struct net_wifi_known known[4];
    KCHECK(WAIT_UNTIL(wifi_known(known, 4) > 0, 3000));    /* the file read */
    starts = sim.starts;
    sim.switch_off = false;
    KCHECK(WAIT_UNTIL(!(status_now().flags & NET_WIFI_FLAG_RFKILL), 3000));
    thread_sleep_ms(1000);
    KCHECK_EQ(sim.starts, starts);              /* not started */
    KCHECK_EQ(status_now().state, NET_WIFI_OFF);
    KCHECK_EQ(wifi_scan(), -ENETDOWN);
    KCHECK_EQ(wifi_enable(true), 0);
    KCHECK(WAIT_UNTIL(sim.started, 3000));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED ||
                      status_now().state == NET_WIFI_DISCONNECTED, 5000));

    sim.switch_off = false;
    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK_EQ(wifi_forget((const uint8_t *)"Kovalen-Test", 12), 0);
    wifi_detach(&sim.hw);
    KCHECK(!wifi_present());
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/* Has the station handled the whole burst: a round with fewer than 16
 * frames after the last full one (the ring was empty then)? Copies the
 * rounds so far to `rounds`. */
static bool burst_handled(struct wifi_test_round *rounds, size_t *count)
{
    *count = wifi_test_rounds(rounds, WIFI_TEST_ROUNDS, false);
    bool full_seen = false, after = false;
    for (size_t i = 0; i < *count; i++) {
        if (rounds[i].rx == 16) {
            full_seen = true;
            after = false;
        } else if (full_seen && rounds[i].rx < 16) {
            after = true;
        }
    }
    return full_seen && after;
}

/*
 * Under load (K170: the Legion lost its AP while httpd served a phone):
 * a burst of CCMP frames bigger than the station's ring, at every poll.
 * One round of the Wi-Fi thread must stay short - at most
 * FRAMES_PER_ROUND (16) decryptions, then the driver's poll again - and
 * the frames past the ring are dropped, not queued without end. Then a
 * flood of data at every poll for longer than the station's 10 s beacon
 * limit: the beacons behind it still get in (the ring keeps its last
 * slots for frames that are not data), so the connection stays.
 */
KTEST_WITH_NETK(wifi_sim_ap_load_keeps_rounds_short_and_beacons_in)
{
    if (wifi_present()) {
        kprintf("      (skipped: a real Wi-Fi adapter is attached)\n");
        return;
    }
    enum { FLOOD = 96, PAYLOAD = 1500 - 8 };
    uint8_t (*flood)[1600] = kcalloc(FLOOD, 1600);
    uint8_t *plain = kmalloc(1600);
    KCHECK(flood != NULL && plain != NULL);
    if (flood == NULL || plain == NULL) {
        kfree(flood);
        kfree(plain);
        return;
    }
    struct cred old = cred_set_current(CRED_ROOT);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    KCHECK(sim_attach(false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    KCHECK(connect_by_name("Kovalen-Test", SIM_PASSPHRASE, false));
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED && sim.keys_ready, 8000));

    /* The burst: 1500-byte frames to us, CCMP with the pairwise key, an
     * EtherType nobody reads. Made before it starts (the AP's work isn't
     * the station's round). */
    static const uint8_t snap[8] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x88, 0xB5 };
    memcpy(plain, snap, 8);
    for (size_t i = 8; i < PAYLOAD + 8; i++)
        plain[i] = (uint8_t)i;
    for (int i = 0; i < FLOOD; i++) {
        uint8_t *f = flood[i];
        header(f, WLAN_DATA, WLAN_FC1_FROM_DS | WLAN_FC1_PROTECTED, sim.sta_mac, ap_bssid[0],
               router_mac);
        KCHECK(ccmp_encrypt(sim.ptk.tk, ++sim.tx_pn, 0, f, WLAN_HDR_LEN, plain, PAYLOAD + 8,
                            f + WLAN_HDR_LEN, 1600 - WLAN_HDR_LEN) > 0);
    }
    uint64_t dropped = wifi_test_rx_dropped();
    wifi_test_round_max_ns(true);
    (void)wifi_test_rounds(NULL, 0, true);
    sim.flood = flood;
    sim.flood_length = WLAN_HDR_LEN + PAYLOAD + 8 + 16;
    sim.flood_per_poll = 80;               /* more than the 64 slots */
    sim.flood_next = 0;
    __atomic_store_n(&sim.flood_count, FLOOD, __ATOMIC_RELEASE);
    KCHECK(WAIT_UNTIL(sim.flood_next == FLOOD, 10000));
    /* Until the ring is empty: a round that found fewer than 16 frames
     * after the last full one. */
    static struct wifi_test_round rounds[WIFI_TEST_ROUNDS];
    size_t count = 0;
    KCHECK(WAIT_UNTIL(burst_handled(rounds, &count), 20000));
    uint64_t round_max = wifi_test_round_max_ns(true);
    uint64_t lost = wifi_test_rx_dropped() - dropped;

    /* The exact check: no round took more than FRAMES_PER_ROUND (16)
     * frames either way - never the whole ring's work (K170). */
    size_t full = 0;
    const struct wifi_test_round *longest = NULL;
    for (size_t i = 0; i < count; i++) {
        KCHECK(rounds[i].rx <= 16 && rounds[i].tx <= 16);
        if (rounds[i].rx == 16)
            full++;
        if (longest == NULL || rounds[i].ns > longest->ns)
            longest = &rounds[i];
    }
    KCHECK(full >= 3);                      /* 72 frames came in rounds of 16 */
    /*
     * The time: each round against the CCMP work measured IN that round
     * (the round's own record), at most twice it and 50 ms - the rest of
     * the round (the driver's poll, copies, the stack's hand-off) must
     * not outweigh the cryptography. K354: this compared the longest
     * round with ONE decryption timed earlier on the test's thread (20 of
     * them + 50 ms); QEMU's pace follows the host's load, and a loaded
     * host made the same 16 decryptions take 292 ms in one round and 194
     * in the one before (the thread's own CPU time equal to the clock's:
     * no other thread ran, the virtual processor itself was slowed) - so
     * a round measured at a slow moment failed against a decryption
     * measured at a fast one. Both sides of the comparison now come from
     * the same moment.
     */
    for (size_t i = 0; i < count; i++)
        if (rounds[i].rx == 16)
            KCHECK(rounds[i].ns <= 2 * rounds[i].crypto_ns + 50000000ull);
    kprintf("      %lu rounds with frames, %lu full; longest %lu us (%lu us of it CCMP, %lu "
            "us the thread's own CPU, %u frames in); %lu of %u frames dropped for room\n",
            (unsigned long)count, (unsigned long)full, round_max / 1000,
            longest != NULL ? longest->crypto_ns / 1000 : 0,
            longest != NULL ? longest->cpu_ns / 1000 : 0, longest != NULL ? longest->rx : 0,
            lost, (unsigned)FLOOD);
    KCHECK(lost > 0);                       /* bounded: the ring did not grow */
    KCHECK_EQ(status_now().state, NET_WIFI_CONNECTED);

    /* Data at every poll for 12 s, beacons behind it: still connected. */
    sim.flood_count = sim.flood_next = 0;
    sim.junk_per_poll = 80;
    uint64_t end = timer_uptime_ms() + 12000;
    bool stayed = true;
    while (timer_uptime_ms() < end && stayed) {
        stayed = status_now().state == NET_WIFI_CONNECTED;
        thread_sleep_ms(100);
    }
    sim.junk_per_poll = 0;
    KCHECK(stayed);

    KCHECK_EQ(wifi_disconnect(), 0);
    KCHECK(WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000));
    wifi_detach(&sim.hw);
    sim.flood = NULL;
    kfree(flood);
    kfree(plain);
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(old);
}

/* ------------------------------------------------- for the benchmarks -- */

/* simap.h. One benchmark at a time, on a kernel thread; the state below
 * is the benchmark's own. */
static struct {
    struct cred old_cred;
    bool begun;
    uint8_t (*pool)[1600];              /* prepared frames from the AP     */
    size_t pool_count, pool_length, pool_next;
    uint8_t *eth;                       /* one frame to send, reused       */
} bench;

#define BENCH_WAIT_NS   10000000000ull  /* a batch that takes longer: failed (16 frames
                                         * take ~0.4 s under QEMU without AES-NI, more
                                         * on a loaded host) */
#define ETHERTYPE_BENCH 0x88B5          /* "local experimental": nobody reads it */

int simap_bench_begin(void)
{
    if (wifi_present())
        return -EBUSY;
    bench.old_cred = cred_set_current(CRED_ROOT);
    bench.begun = true;
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(SIM_STORE);
    if (!sim_attach(false))
        return -ENODEV;
    if (!WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000) ||
        !connect_by_name(ap_ssid[0], SIM_PASSPHRASE, false) ||
        !WAIT_UNTIL(status_now().state == NET_WIFI_CONNECTED && sim.keys_ready, 8000))
        return -ETIMEDOUT;
    int index = wifi_netdev_index();
    if (index < 0)
        return -ENODEV;
    struct netdev *dev = netdev_at((size_t)index);
    if (!WAIT_UNTIL(dev->link_up && dev->ip.address == SIM_CLIENT, 10000))
        return -ETIMEDOUT;
    return 0;
}

int simap_bench_rx_prepare(size_t count, size_t payload)
{
    if (count == 0 || payload < 8 || payload > 1500 || !sim.keys_ready)
        return -EINVAL;
    kfree(bench.pool);
    bench.pool = kcalloc(count, sizeof *bench.pool);
    if (bench.pool == NULL)
        return -ENOMEM;
    uint8_t *plain = kmalloc(1600);
    if (plain == NULL) {
        kfree(bench.pool);
        bench.pool = NULL;
        return -ENOMEM;
    }
    static const uint8_t snap[8] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00,
                                     ETHERTYPE_BENCH >> 8, ETHERTYPE_BENCH & 0xFF };
    memcpy(plain, snap, 8);
    for (size_t i = 8; i < payload + 8; i++)
        plain[i] = (uint8_t)i;
    for (size_t i = 0; i < count; i++) {
        uint8_t *f = bench.pool[i];
        header(f, WLAN_DATA, WLAN_FC1_FROM_DS | WLAN_FC1_PROTECTED, sim.sta_mac, ap_bssid[0],
               router_mac);
        if (ccmp_encrypt(sim.ptk.tk, ++sim.tx_pn, 0, f, WLAN_HDR_LEN, plain, payload + 8,
                         f + WLAN_HDR_LEN, sizeof bench.pool[0] - WLAN_HDR_LEN) < 0) {
            kfree(plain);
            return -EINVAL;
        }
    }
    kfree(plain);
    bench.pool_count = count;
    bench.pool_length = WLAN_HDR_LEN + payload + 8 + CCMP_HDR_LEN + CCMP_MIC_LEN;
    bench.pool_next = 0;
    /* The flood mechanism of the load test hands them over. */
    sim.flood = bench.pool;
    sim.flood_length = bench.pool_length;
    sim.flood_next = 0;
    __atomic_store_n(&sim.flood_count, 0, __ATOMIC_RELEASE);
    return 0;
}

uint64_t simap_bench_rx_batch(size_t n)
{
    if (bench.pool == NULL || n == 0 || bench.pool_next + n > bench.pool_count)
        return 0;
    struct netdev *dev = netdev_at((size_t)wifi_netdev_index());
    uint64_t target = __atomic_load_n(&dev->rx_packets, __ATOMIC_ACQUIRE) + n;
    sim.flood_per_poll = n;
    uint64_t start = timer_uptime_ns();
    bench.pool_next += n;
    __atomic_store_n(&sim.flood_count, bench.pool_next, __ATOMIC_RELEASE);
    wifi_hw_kick(&sim.hw);
    while (__atomic_load_n(&dev->rx_packets, __ATOMIC_ACQUIRE) < target) {
        if (timer_uptime_ns() - start > BENCH_WAIT_NS)
            return 0;
        thread_yield();
    }
    return timer_uptime_ns() - start;
}

uint64_t simap_bench_tx_batch(size_t n, size_t length)
{
    if (n == 0 || length < ETH_HEADER || length > ETH_FRAME_MAX)
        return 0;
    if (bench.eth == NULL && (bench.eth = kmalloc(ETH_FRAME_MAX)) == NULL)
        return 0;
    int index = wifi_netdev_index();
    if (index < 0)
        return 0;
    struct netdev *dev = netdev_at((size_t)index);
    memcpy(bench.eth, router_mac, 6);
    memcpy(bench.eth + 6, dev->mac, 6);
    put_be16(bench.eth + 12, ETHERTYPE_BENCH);
    for (size_t i = ETH_HEADER; i < length; i++)
        bench.eth[i] = (uint8_t)i;
    sim.bench_tx_count_only = true;
    unsigned target = __atomic_load_n(&sim.bench_tx_seen, __ATOMIC_ACQUIRE) + (unsigned)n;
    uint64_t start = timer_uptime_ns();
    for (size_t sent = 0; sent < n;) {
        int err = netdev_transmit(dev, bench.eth, length);
        if (err == 0) {
            sent++;
        } else if (err != -EAGAIN || timer_uptime_ns() - start > BENCH_WAIT_NS) {
            sim.bench_tx_count_only = false;
            return 0;                   /* (-EAGAIN: the ring is full for now) */
        } else {
            thread_yield();
        }
    }
    while (__atomic_load_n(&sim.bench_tx_seen, __ATOMIC_ACQUIRE) < target) {
        if (timer_uptime_ns() - start > BENCH_WAIT_NS) {
            sim.bench_tx_count_only = false;
            return 0;
        }
        thread_yield();
    }
    sim.bench_tx_count_only = false;
    return timer_uptime_ns() - start;
}

void simap_bench_end(void)
{
    if (!bench.begun)
        return;
    if (wifi_present()) {               /* (only ours: begin checked) */
        (void)wifi_disconnect();
        WAIT_UNTIL(status_now().state == NET_WIFI_DISCONNECTED, 3000);
        wifi_detach(&sim.hw);
    }
    sim.flood = NULL;
    sim.flood_count = sim.flood_next = sim.flood_per_poll = 0;
    kfree(bench.pool);
    kfree(bench.eth);
    bench.pool = NULL;
    bench.eth = NULL;
    bench.pool_count = bench.pool_next = 0;
    vfs_unlink(SIM_STORE);
    wifi_set_store_path(WIFI_STORE_PATH);
    cred_set_current(bench.old_cred);
    bench.begun = false;
}
