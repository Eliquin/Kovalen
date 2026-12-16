/*
 * fuzz_eapol.c - the WPA2 handshake's frames, from an access point (or
 * someone pretending to be one) (tools/fuzz/net).
 *
 * The handshake runs in netk (user/programs/netk: wpa.c, eapol.c,
 * wpa_keys.c), and that is what is fuzzed here; CCMP, which stayed in the
 * kernel, has its own target (fuzz_ccmp.c). The first byte picks a mode:
 *
 *   0  raw: the rest is an EAPOL frame as received. It goes through the
 *      parsers one at a time: the 512-byte limit, eapol_parse_key,
 *      eapol_check_mic with a key, aes_key_unwrap of the key data,
 *      eapol_parse_key_data of the result.
 *   1  well made: the rest is the PLAIN key data (elements, KDEs) of a
 *      message 3. The harness wraps it with the KEK and builds the frame
 *      with the right MIC, as a real AP that knows the password would.
 *      So the MIC and the unwrap must succeed - those are checked - and
 *      the fuzzer's bytes reach eapol_parse_key_data, the parser an
 *      attacker who knows the password (any guest on the network) can
 *      feed.
 *   2  the handshake: netk's state machine (wpa.c) talks to an access
 *      point the fuzzer steers. It starts with a message 1; the rest is
 *      records, each a kind byte and what that kind reads:
 *        kind & 7 == 1  a message 3 made right with the keys of the
 *                       latest message 1 (bit 6: of the one before);
 *                       bit 4: its key data starts with the beacon's RSN
 *                       element and a GTK KDE (16 bytes from the input),
 *                       so it gets far; then length (1) more bytes;
 *                       bit 5: the replay counter is not moved on
 *                   2   a group key message 1 made right with the keys
 *                       in use: key id (1), 16 bytes of GTK; bit 4: the
 *                       key data is length (1) raw bytes instead;
 *                       bit 5: the replay counter is not moved on
 *                   3   a new message 1: an ANonce (32 bytes)
 *                   4   netk restarts: a new handshake number, resumed
 *                       with the keys in use if there are any
 *                 else  a raw frame: length (2), the bytes
 *      Promises checked: every frame netk sends parses and fits; its
 *      message 2 carries a right MIC and our RSN element; keys are
 *      handed over only for a frame made right (with the keys it was
 *      made with), never for a raw one; a failure message fits.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "abi/net.h"
#include "netk.h"
#include "eapol.h"
#include "wpa_keys.h"
#include "lib/aes.h"

const char *fuzz_target_name = "eapol";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "eapol: broken promise: %s\n", #c); abort(); } } while (0)

static const uint8_t kck[16] = "kck-for-fuzzing";
static const uint8_t kek[16] = "kek-for-fuzzing";

/* ------------------------------------------------ modes 0 and 1 -- */

static void handle(uint8_t *frame, size_t length, bool must_be_good)
{
    if (length > EAPOL_FRAME_MAX)
        return;
    struct eapol_key k;
    if (!eapol_parse_key(frame, length, &k)) {
        CHECK(!must_be_good);
        return;
    }
    CHECK(k.data + k.data_length <= frame + length);
    bool mic_ok = eapol_check_mic(frame, length, kck);
    CHECK(mic_ok || !must_be_good);
    if (k.data_length < 24 || k.data_length % 8 != 0) {
        CHECK(!must_be_good);
        return;
    }
    uint8_t data[EAPOL_FRAME_MAX];
    bool unwrapped = aes_key_unwrap(kek, k.data, k.data_length, data);
    CHECK(unwrapped || !must_be_good);
    /* Unwrapped or not (zeros then), parse what is there: the parser
     * must never trust its input either way. */
    uint8_t gtk[WPA_GTK_MAX];
    size_t gtk_len = 0;
    unsigned gtk_id = 0;
    const uint8_t *rsn = NULL;
    if (eapol_parse_key_data(data, k.data_length - 8, gtk, &gtk_len, &gtk_id, &rsn)) {
        CHECK(gtk_len <= WPA_GTK_MAX);
        if (rsn)
            CHECK(rsn >= data && rsn + 2 + rsn[1] <= data + k.data_length - 8);
    }
}

/* Key data padded as 12.7.2 says (DD 00 ..., a multiple of 8, at least
 * 16), wrapped with `key`; the wrapped length. */
static size_t wrap(const uint8_t key[16], uint8_t *plain, size_t n, uint8_t *wrapped)
{
    bool first = true;
    while (n < 16 || n % 8 != 0) {
        plain[n++] = first ? 0xDD : 0;
        first = false;
    }
    if (!aes_key_wrap(key, plain, n, wrapped))
        abort();                        /* n was padded to a valid size above */
    return n + 8;
}

/* ------------------------------------------------------- mode 3 -- */

static const uint8_t AA[6]  = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
static const uint8_t SPA[6] = { 0x00, 0x0c, 0x41, 0x82, 0xb2, 0x55 };
static const uint8_t AP_RSN[22] = {
    48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
    1, 0, 0x00, 0x0F, 0xAC, 2, 0x0c, 0,
};
static const uint8_t OWN_RSN[22] = {
    48, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
    1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0,
};
static const uint8_t pmk[32] = "a pmk the fuzzer always uses...";

#define AES_PAIRWISE (EAPOL_KEY_INFO_VERSION_AES | EAPOL_KEY_INFO_PAIRWISE)

static struct {
    uint32_t number;                    /* the handshake's                  */
    uint64_t replay;                    /* the AP's counter                 */
    uint8_t  anonce[2][32];             /* [0] latest message 1             */
    struct wpa_ptk ptk[2];              /* from netk's answers to them      */
    bool     answered[2];
    struct wpa_ptk in_use;              /* what netk installed              */
    bool     installed;
    /* The frame being handed over, if made right: the keys it was made
     * with. Keys may be installed only then. */
    bool     made_right;
    const struct wpa_ptk *made_with;
    bool     from_message_1;            /* the harness's own message 1      */
    const uint8_t *frame;               /* the frame being handed over      */
    size_t   frame_length;
    uint32_t keys_calls;
} ap;

static uint32_t random_state;

static int k_dhcp_send(uint32_t adapter, const void *message, size_t size, uint32_t from)
{
    CHECK(!"the handshake sent a DHCP message");
    return -EINVAL;
}

static int k_address(const struct net_svc_address *a)
{
    CHECK(!"the handshake set an address");
    return -EINVAL;
}

static int k_eapol_send(uint32_t number, const void *frame, size_t size)
{
    CHECK(number == ap.number);
    CHECK(size > 0 && size <= NET_SVC_EAPOL_MAX);
    uint8_t copy[NET_SVC_EAPOL_MAX];
    memcpy(copy, frame, size);
    struct eapol_key k;
    CHECK(eapol_parse_key(copy, size, &k));
    bool pairwise = (k.info & EAPOL_KEY_INFO_PAIRWISE) != 0;
    if (pairwise && !(k.info & EAPOL_KEY_INFO_SECURE) && k.data_length > 0) {
        /* Message 2: the answer to the message 1 being handed over (the
         * harness's, or a raw one: message 1 has no MIC, anyone may send
         * it). Its MIC proves the keys for that ANonce. */
        struct eapol_key one;
        uint8_t in[EAPOL_FRAME_MAX];
        CHECK(ap.frame != NULL && ap.frame_length <= sizeof in);
        memcpy(in, ap.frame, ap.frame_length);
        CHECK(eapol_parse_key(in, ap.frame_length, &one));
        struct wpa_ptk p;
        wpa_derive_ptk(pmk, AA, SPA, one.nonce, k.nonce, &p);
        CHECK(eapol_check_mic(copy, size, p.kck));
        CHECK(k.data_length == sizeof OWN_RSN && memcmp(k.data, OWN_RSN, sizeof OWN_RSN) == 0);
        if (ap.from_message_1) {
            ap.ptk[0] = p;
            ap.answered[0] = true;
        }
    }
    return 0;
}

static int k_keys(const struct net_svc_keys *keys)
{
    CHECK(keys->handshake == ap.number);
    CHECK(ap.made_right);               /* never for a forged or raw frame  */
    ap.keys_calls++;
    if (keys->what & NET_SVC_KEYS_PAIRWISE) {
        CHECK(memcmp(keys->tk, ap.made_with->tk, 16) == 0);
        CHECK(memcmp(keys->kck, ap.made_with->kck, 16) == 0);
        ap.in_use = *ap.made_with;
        ap.installed = true;
    }
    if (keys->what & NET_SVC_KEYS_GROUP)
        CHECK(keys->gtk_len <= NET_SVC_GTK_MAX && keys->gtk_id <= 3);
    return 0;
}

static int k_failed(uint32_t number, uint32_t reason, const char *message)
{
    CHECK(number == ap.number);
    CHECK(strnlen(message, NET_SVC_MESSAGE_MAX) < NET_SVC_MESSAGE_MAX);
    return 0;
}

static void k_random(void *out, size_t size)
{
    uint8_t *p = out;
    for (size_t i = 0; i < size; i++) {
        random_state = random_state * 1103515245u + 12345u;
        p[i] = (uint8_t)(random_state >> 16);
    }
}

static const struct netk_io kernel = {
    k_dhcp_send, k_address, k_eapol_send, k_keys, k_failed, k_random,
};

static void begin(bool resumed)
{
    struct net_svc_handshake h;
    memset(&h, 0, sizeof h);
    h.flags = NET_SVC_HANDSHAKE_ACTIVE | (resumed ? NET_SVC_HANDSHAKE_RESUMED : 0);
    memcpy(h.pmk, pmk, 32);
    memcpy(h.aa, AA, 6);
    memcpy(h.spa, SPA, 6);
    memcpy(h.own_rsn, OWN_RSN, sizeof OWN_RSN);
    h.own_rsn_len = sizeof OWN_RSN;
    memcpy(h.ap_rsn, AP_RSN, sizeof AP_RSN);
    h.ap_rsn_len = sizeof AP_RSN;
    if (resumed) {
        memcpy(h.kck, ap.in_use.kck, 16);
        memcpy(h.kek, ap.in_use.kek, 16);
        h.replay = ap.replay;
    }
    ap.number++;
    wpa_handshake(ap.number, &h);
}

static void hand_over(const uint8_t *frame, size_t length, const struct wpa_ptk *made_with)
{
    ap.made_right = made_with != NULL;
    ap.made_with = made_with;
    ap.frame = frame;
    ap.frame_length = length;
    wpa_receive(ap.number, frame, length);
    ap.made_right = false;
    ap.made_with = NULL;
    ap.frame = NULL;
}

static void message_1(const uint8_t anonce[32])
{
    memcpy(ap.anonce[1], ap.anonce[0], 32);
    ap.ptk[1] = ap.ptk[0];
    ap.answered[1] = ap.answered[0];
    memcpy(ap.anonce[0], anonce, 32);
    ap.answered[0] = false;
    uint8_t f[EAPOL_FRAME_MAX];
    size_t n = eapol_build_key(f, AES_PAIRWISE | EAPOL_KEY_INFO_ACK, 16, ++ap.replay, anonce,
                               NULL, 0, NULL);
    ap.from_message_1 = true;
    hand_over(f, n, NULL);
    ap.from_message_1 = false;
}

/* A frame with a MIC from `keys` around key data `plain` (n bytes, room
 * for padding), wrapped with keys->kek. */
static void keyed(uint16_t info, const struct wpa_ptk *keys, uint8_t *plain, size_t n,
                  const uint8_t anonce[32], bool same_replay)
{
    uint8_t wrapped[EAPOL_FRAME_MAX];
    size_t w = wrap(keys->kek, plain, n, wrapped);
    uint64_t replay = same_replay ? ap.replay : ++ap.replay;
    uint8_t f[EAPOL_FRAME_MAX];
    size_t len = eapol_build_key(f, info, 16, replay, anonce, wrapped, w, NULL);
    if (len == 0)
        return;
    wpa_eapol_mic(keys->kck, f, len, f + EAPOL_OFF_MIC);
    hand_over(f, len, keys);
}

#define PLAIN_ROOM (EAPOL_FRAME_MAX - EAPOL_HEADER - EAPOL_KEY_BODY - 8 - 8)

static void handshake(struct fuzz_input *in)
{
    wpa_reset();
    memset(&ap, 0, sizeof ap);
    random_state = 1;
    begin(false);
    uint8_t anonce[32];
    fuzz_bytes(in, anonce, 32);
    message_1(anonce);
    for (int records = 0; fuzz_left(in) > 0 && records < 24; records++) {
        uint8_t kind = fuzz_u8(in);
        uint8_t plain[EAPOL_FRAME_MAX], f[EAPOL_FRAME_MAX];
        switch (kind & 7) {
        case 1: {
            int which = (kind & 0x40) ? 1 : 0;
            if (!ap.answered[which])
                break;
            size_t n = 0;
            if (kind & 0x10) {
                memcpy(plain, AP_RSN, sizeof AP_RSN);
                n = sizeof AP_RSN;
                const uint8_t kde[8] = { 0xDD, 22, 0x00, 0x0F, 0xAC, 0x01, 1, 0 };
                memcpy(plain + n, kde, 8);
                n += 8;
                for (int i = 0; i < 16; i++)
                    plain[n++] = fuzz_u8(in);
            }
            n += fuzz_bytes(in, plain + n, fuzz_u8(in) % (PLAIN_ROOM - n + 1));
            keyed(AES_PAIRWISE | EAPOL_KEY_INFO_INSTALL | EAPOL_KEY_INFO_ACK | EAPOL_KEY_INFO_MIC |
                  EAPOL_KEY_INFO_SECURE | EAPOL_KEY_INFO_ENCRYPTED,
                  &ap.ptk[which], plain, n, ap.anonce[which], (kind & 0x20) != 0);
            break;
        }
        case 2: {
            if (!ap.installed)
                break;
            size_t n;
            if (kind & 0x10) {
                n = fuzz_bytes(in, plain, fuzz_u8(in) % (PLAIN_ROOM + 1));
            } else {
                const uint8_t kde[8] = { 0xDD, 22, 0x00, 0x0F, 0xAC, 0x01, fuzz_u8(in), 0 };
                memcpy(plain, kde, 8);
                n = 8 + fuzz_bytes(in, plain + 8, 16);
            }
            uint8_t zero[32] = { 0 };
            keyed(EAPOL_KEY_INFO_VERSION_AES | EAPOL_KEY_INFO_ACK | EAPOL_KEY_INFO_MIC |
                  EAPOL_KEY_INFO_SECURE | EAPOL_KEY_INFO_ENCRYPTED,
                  &ap.in_use, plain, n, zero, (kind & 0x20) != 0);
            break;
        }
        case 3:
            fuzz_bytes(in, anonce, 32);
            message_1(anonce);
            break;
        case 4:
            wpa_reset();
            begin(ap.installed);
            ap.answered[0] = ap.answered[1] = false;
            break;
        default: {
            size_t n = fuzz_bytes(in, f, fuzz_u16(in) % (EAPOL_FRAME_MAX + 1));
            hand_over(f, n, NULL);
            break;
        }
        }
    }
    struct net_svc_handshake over;
    memset(&over, 0, sizeof over);
    wpa_handshake(ap.number, &over);
}

/* ----------------------------------------------------------------- -- */

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    netk_io = &kernel;
    if (size < 1)
        return 0;
    uint8_t mode = data[0] % 3;
    data++;
    size--;
    if (mode == 0) {
        uint8_t frame[EAPOL_FRAME_MAX];
        if (size > sizeof frame)
            return 0;
        memcpy(frame, data, size);
        handle(frame, size, false);
    } else if (mode == 1) {
        uint8_t plain[EAPOL_FRAME_MAX], wrapped[EAPOL_FRAME_MAX];
        size_t n = size < PLAIN_ROOM ? size : PLAIN_ROOM;
        memcpy(plain, data, n);
        size_t w = wrap(kek, plain, n, wrapped);
        uint8_t frame[EAPOL_FRAME_MAX], nonce[32] = { 1 };
        size_t length = eapol_build_key(frame, 0x13CA, 16, 2, nonce, wrapped, w, kck);
        if (length == 0)
            return 0;
        handle(frame, length, true);
    } else {
        struct fuzz_input in = { data, size, 0 };
        handshake(&in);
    }
    return 0;
}
