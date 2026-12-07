/*
 * wpa.c - the WPA2 key handshakes, station side (IEEE 802.11-2020 12.7.6
 * and 12.7.7). Moved out of the kernel's Wi-Fi station (src/net/wifi/
 * wifi.c) with the same rules; eapol.h shows the four messages.
 *
 * The kernel associates with the access point, then hands us the
 * handshake (NET_SVC_EVENT_HANDSHAKE: the PMK, both addresses, both RSN
 * elements and a number) and every EAPOL frame for it. We answer through
 * the kernel (NET_SVC_EAPOL_SEND) and give it the keys (NET_SVC_KEYS);
 * the kernel encrypts and decrypts with them. A frame or an answer for an
 * older handshake number is dropped on both sides.
 *
 * Every EAPOL frame comes from the air, so anyone in range can send one.
 * The rules that keep a forged one harmless:
 *   - message 1 has no MIC: it never changes the keys in use or the
 *     replay counter; its keys wait until a message 3 proves them;
 *   - two messages 1 are remembered, not one: a forged one arriving
 *     between the real message 1 and message 3 must not push out the
 *     keys the real message 3 is for (K35);
 *   - a repeated message 3 (our message 4 got lost) is answered, but its
 *     keys are not installed again: that would reset the packet numbers,
 *     the KRACK attack (CVE-2017-13077);
 *   - message 3's RSN element must be the one the beacon showed: a
 *     difference is a downgrade attempt;
 *   - the replay counter only moves on a frame whose MIC checked out.
 */
#include "netk.h"
#include "eapol.h"
#include "wpa_keys.h"
#include "lib/aes.h"
#include "lib/sha256.h"                 /* secure_zero, constant_time_equal */

/* What one message 1 led to: its ANonce, our SNonce and the keys from
 * both (the TPTK of IEEE 802.11 12.7.6), waiting for message 3. */
struct pending_keys {
    bool ready;
    uint8_t anonce[WPA_NONCE_LEN], snonce[WPA_NONCE_LEN];
    struct wpa_ptk tptk;
};

static struct {
    bool     active;
    uint32_t number;
    uint8_t  pmk[WPA_PMK_LEN];
    uint8_t  aa[6], spa[6];
    uint8_t  own_rsn[NET_SVC_RSN_MAX], ap_rsn[NET_SVC_RSN_MAX];
    size_t   own_rsn_len, ap_rsn_len;
    /* The keys in use (ptk), and the ones the last two messages 1 made
     * (pending[0] the newer). */
    struct wpa_ptk ptk;
    bool     ptk_installed;
    struct pending_keys pending[2];
    /* The replay counter of the last EAPOL-Key frame whose MIC checked
     * out. Message 1 has no MIC, so it never moves it: else one forged
     * message 1 with a huge counter would make us ignore the real AP. */
    uint64_t replay;
    bool     replay_valid;
} hs;

static void forget(void)
{
    secure_zero(&hs, sizeof hs);
}

void wpa_reset(void)
{
    forget();
}

void wpa_handshake(uint32_t number, const struct net_svc_handshake *h)
{
    if (!(h->flags & NET_SVC_HANDSHAKE_ACTIVE)) {
        if (hs.active && hs.number == number)
            netk_log("handshake %u: over", number);
        forget();
        return;
    }
    forget();
    if (h->own_rsn_len > NET_SVC_RSN_MAX || h->ap_rsn_len > NET_SVC_RSN_MAX)
        return;                         /* (the kernel never sends this) */
    hs.active = true;
    hs.number = number;
    memcpy(hs.pmk, h->pmk, WPA_PMK_LEN);
    memcpy(hs.aa, h->aa, 6);
    memcpy(hs.spa, h->spa, 6);
    memcpy(hs.own_rsn, h->own_rsn, h->own_rsn_len);
    hs.own_rsn_len = h->own_rsn_len;
    memcpy(hs.ap_rsn, h->ap_rsn, h->ap_rsn_len);
    hs.ap_rsn_len = h->ap_rsn_len;
    if (h->flags & NET_SVC_HANDSHAKE_RESUMED) {
        /* A restarted netk, while connected: the keys in use, so that a
         * group key handshake or a renewal still works. */
        memcpy(hs.ptk.kck, h->kck, WPA_KCK_LEN);
        memcpy(hs.ptk.kek, h->kek, WPA_KEK_LEN);
        hs.ptk_installed = true;
        hs.replay = h->replay;
        hs.replay_valid = true;
        netk_log("handshake %u: resumed (connected; keys in use)", number);
    } else {
        netk_log("handshake %u: begun with %02x:%02x:%02x:%02x:%02x:%02x", number,
                 h->aa[0], h->aa[1], h->aa[2], h->aa[3], h->aa[4], h->aa[5]);
    }
}

static void send_eapol(const uint8_t *frame, size_t length, const char *what)
{
    int err = netk_io->eapol_send(hs.number, frame, length);
    if (err < 0)
        netk_log("handshake %u: %s could not be sent (%s)", hs.number, what, error_name(-err));
}

static void failed(const char *why)
{
    netk_log("handshake %u: failed (%s)", hs.number, why);
    netk_io->failed(hs.number, NET_WIFI_FAIL_AUTH, why);
    forget();                           /* the kernel ends it; nothing more */
}

static void install(uint32_t what, const struct wpa_ptk *ptk, const uint8_t *gtk,
                    size_t gtk_len, unsigned gtk_id, const uint8_t *rsc)
{
    struct net_svc_keys k;
    memset(&k, 0, sizeof k);
    k.handshake = hs.number;
    k.what = what;
    if (what & NET_SVC_KEYS_PAIRWISE) {
        memcpy(k.kck, ptk->kck, sizeof k.kck);
        memcpy(k.kek, ptk->kek, sizeof k.kek);
        memcpy(k.tk, ptk->tk, sizeof k.tk);
    }
    if (what & NET_SVC_KEYS_GROUP) {
        k.gtk_id = gtk_id;
        k.gtk_len = (uint32_t)gtk_len;
        memcpy(k.gtk, gtk, gtk_len);
        memcpy(k.rsc, rsc, 8);
    }
    k.replay = hs.replay;
    int err = netk_io->keys(&k);
    secure_zero(&k, sizeof k);
    if (err < 0)
        netk_log("handshake %u: the kernel did not take the keys (%s)", hs.number,
                 error_name(-err));
}

static void message_1(const struct eapol_key *k)
{
    /* The keys it leads to wait in pending[0] until a message 3 proves
     * them; the previous message 1's keys move to pending[1] and stay
     * usable (K35: anyone can send a message 1, so a newer one is not
     * proof the older one is stale). */
    netk_log("handshake %u: message 1 of 4 received (replay counter %lu)", hs.number,
             (unsigned long)k->replay);
    hs.pending[1] = hs.pending[0];
    struct pending_keys *p = &hs.pending[0];
    memcpy(p->anonce, k->nonce, WPA_NONCE_LEN);
    netk_io->random(p->snonce, WPA_NONCE_LEN);
    wpa_derive_ptk(hs.pmk, hs.aa, hs.spa, p->anonce, p->snonce, &p->tptk);
    p->ready = true;
    uint8_t out[EAPOL_FRAME_MAX];
    size_t n = eapol_build_key(out, EAPOL_KEY_INFO_VERSION_AES | EAPOL_KEY_INFO_PAIRWISE |
                                   EAPOL_KEY_INFO_MIC, 0, k->replay, p->snonce,
                               hs.own_rsn, hs.own_rsn_len, p->tptk.kck);
    send_eapol(out, n, "message 2 of 4");
}

static void message_3(uint8_t *frame, size_t length, const struct eapol_key *k)
{
    /* Either for the keys one of the last two messages 1 made (pending:
     * the MIC says which, and its ANonce must match), or - when our
     * message 4 got lost and the AP sends message 3 again - for the keys
     * already in use: answered, not installed again (KRACK). */
    const struct wpa_ptk *keys = NULL;
    struct pending_keys *used = NULL;
    bool repeat = false;
    for (int i = 0; i < 2 && keys == NULL; i++) {
        struct pending_keys *p = &hs.pending[i];
        if (p->ready && eapol_check_mic(frame, length, p->tptk.kck)) {
            if (!constant_time_equal(k->nonce, p->anonce, WPA_NONCE_LEN)) {
                netk_log("handshake %u: message 3 has a different ANonce: ignored", hs.number);
                return;
            }
            keys = &p->tptk;
            used = p;
            if (i == 1)
                netk_log("handshake %u: message 3 is for the earlier message 1 (a newer "
                         "message 1 came between: forged or repeated)", hs.number);
        }
    }
    if (keys == NULL && hs.ptk_installed && eapol_check_mic(frame, length, hs.ptk.kck)) {
        keys = &hs.ptk;
        repeat = true;
    } else if (keys == NULL && !hs.pending[0].ready && !hs.ptk_installed) {
        return;                                 /* message 3 before message 1 */
    } else if (keys == NULL) {
        netk_log("handshake %u: message 3 has a wrong MIC: ignored", hs.number);
        return;
    }
    if (!(k->info & EAPOL_KEY_INFO_ENCRYPTED) || k->data_length < 24 ||
        k->data_length % 8 != 0) {
        failed("message 3 has no wrapped key");
        return;
    }
    uint8_t data[EAPOL_FRAME_MAX];
    if (!aes_key_unwrap(keys->kek, k->data, k->data_length, data)) {
        failed("the group key did not unwrap");
        return;
    }
    size_t data_length = k->data_length - 8;
    const uint8_t *rsn;
    size_t gtk_len = 0;
    unsigned gtk_id = 0;
    uint8_t gtk[WPA_GTK_MAX];
    bool ok = eapol_parse_key_data(data, data_length, gtk, &gtk_len, &gtk_id, &rsn);
    if (!ok || rsn == NULL || rsn[1] + 2u != hs.ap_rsn_len ||
        memcmp(rsn, hs.ap_rsn, hs.ap_rsn_len) != 0) {
        secure_zero(data, sizeof data);
        secure_zero(gtk, sizeof gtk);
        failed("its security settings changed: an attack?");
        return;
    }
    if (gtk_len != WPA_TK_LEN) {
        secure_zero(data, sizeof data);
        secure_zero(gtk, sizeof gtk);
        failed("no usable group key");
        return;
    }
    netk_log("handshake %u: message 3 of 4 checks out (group key %u)%s", hs.number, gtk_id,
             repeat ? " - a repeat: keys kept" : "");
    hs.replay = k->replay;
    hs.replay_valid = true;
    uint8_t out[EAPOL_FRAME_MAX];
    size_t n = eapol_build_key(out, EAPOL_KEY_INFO_VERSION_AES | EAPOL_KEY_INFO_PAIRWISE |
                                   EAPOL_KEY_INFO_MIC | EAPOL_KEY_INFO_SECURE, 0, k->replay,
                               NULL, NULL, 0, keys->kck);
    /* Message 4 first, under the old keys (or none); then the new keys. */
    send_eapol(out, n, "message 4 of 4");
    if (!repeat) {
        hs.ptk = used->tptk;
        hs.ptk_installed = true;
        install(NET_SVC_KEYS_PAIRWISE | NET_SVC_KEYS_GROUP, &hs.ptk, gtk, gtk_len, gtk_id,
                k->rsc);
        secure_zero(hs.pending, sizeof hs.pending);
    } else {
        install(NET_SVC_KEYS_GROUP, NULL, gtk, gtk_len, gtk_id, k->rsc);
    }
    secure_zero(gtk, sizeof gtk);
    secure_zero(data, sizeof data);
}

static void group_message_1(uint8_t *frame, size_t length, const struct eapol_key *k)
{
    if (!eapol_check_mic(frame, length, hs.ptk.kck)) {
        netk_log("handshake %u: group key message has a wrong MIC: ignored", hs.number);
        return;
    }
    uint8_t data[EAPOL_FRAME_MAX];
    if (k->data_length < 24 || k->data_length % 8 != 0 ||
        !aes_key_unwrap(hs.ptk.kek, k->data, k->data_length, data)) {
        netk_log("handshake %u: group key message: the key did not unwrap", hs.number);
        return;
    }
    uint8_t gtk[WPA_GTK_MAX];
    size_t gtk_len = 0;
    unsigned gtk_id = 0;
    if (!eapol_parse_key_data(data, k->data_length - 8, gtk, &gtk_len, &gtk_id, NULL) ||
        gtk_len != WPA_TK_LEN) {
        secure_zero(data, sizeof data);
        secure_zero(gtk, sizeof gtk);
        netk_log("handshake %u: group key message without a usable key", hs.number);
        return;
    }
    hs.replay = k->replay;
    hs.replay_valid = true;
    install(NET_SVC_KEYS_GROUP, NULL, gtk, gtk_len, gtk_id, k->rsc);
    secure_zero(gtk, sizeof gtk);
    secure_zero(data, sizeof data);
    uint8_t out[EAPOL_FRAME_MAX];
    size_t n = eapol_build_key(out, EAPOL_KEY_INFO_VERSION_AES | EAPOL_KEY_INFO_MIC |
                                   EAPOL_KEY_INFO_SECURE, 0, k->replay, NULL, NULL, 0,
                               hs.ptk.kck);
    send_eapol(out, n, "group message 2 of 2");
}

void wpa_receive(uint32_t number, const uint8_t *payload, size_t length)
{
    static uint8_t frame[EAPOL_FRAME_MAX];
    if (!hs.active || number != hs.number || length > sizeof frame)
        return;
    memcpy(frame, payload, length);
    struct eapol_key k;
    if (!eapol_parse_key(frame, length, &k))
        return;                         /* not an RSN EAPOL-Key frame */
    if ((k.info & EAPOL_KEY_INFO_VERSION_MASK) != EAPOL_KEY_INFO_VERSION_AES) {
        netk_log("handshake %u: the AP uses key descriptor version %u (only 2, AES, is "
                 "supported)", hs.number, k.info & EAPOL_KEY_INFO_VERSION_MASK);
        return;
    }
    bool pairwise = k.info & EAPOL_KEY_INFO_PAIRWISE;
    bool ack = k.info & EAPOL_KEY_INFO_ACK, mic = k.info & EAPOL_KEY_INFO_MIC;
    if (!ack)
        return;
    if (hs.replay_valid && k.replay <= hs.replay)
        return;                         /* an old replay counter */
    if (pairwise && !mic)
        message_1(&k);
    else if (pairwise && mic && (k.info & EAPOL_KEY_INFO_INSTALL))
        message_3(frame, length, &k);
    else if (!pairwise && mic && (k.info & EAPOL_KEY_INFO_SECURE) && hs.ptk_installed)
        group_message_1(frame, length, &k);
    secure_zero(frame, sizeof frame);
}
