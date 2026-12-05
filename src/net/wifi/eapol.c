/*
 * eapol.c - building and reading EAPOL-Key frames. See eapol.h.
 */
#include "net/wifi/eapol.h"
#include "net/wifi/wpa_crypto.h"
#include "lib/sha256.h"                 /* constant_time_equal */
#include "lib/string.h"

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

bool eapol_parse_key(const uint8_t *f, size_t length, struct eapol_key *out)
{
    if (length < EAPOL_HEADER + EAPOL_KEY_BODY)
        return false;
    if (f[1] != 3)
        return false;                   /* not an EAPOL-Key frame */
    size_t body = get16(f + 2);
    if (body < EAPOL_KEY_BODY || EAPOL_HEADER + body > length)
        return false;
    if (f[4] != 2)
        return false;                   /* not the RSN descriptor */
    size_t data_length = get16(f + EAPOL_OFF_DATA_LEN);
    if (EAPOL_KEY_BODY + data_length > body)
        return false;
    out->info = get16(f + EAPOL_OFF_INFO);
    out->key_length = get16(f + EAPOL_OFF_KEY_LEN);
    out->replay = 0;
    for (int i = 0; i < 8; i++)
        out->replay = out->replay << 8 | f[EAPOL_OFF_REPLAY + i];
    out->nonce = f + EAPOL_OFF_NONCE;
    out->rsc = f + EAPOL_OFF_RSC;
    out->mic = f + EAPOL_OFF_MIC;
    out->data = f + EAPOL_OFF_DATA;
    out->data_length = data_length;
    return true;
}

size_t eapol_build_key(uint8_t *out, uint16_t info, uint16_t key_length, uint64_t replay,
                       const uint8_t *nonce, const uint8_t *data, size_t data_length,
                       const uint8_t *kck)
{
    size_t total = EAPOL_OFF_DATA + data_length;
    if (total > EAPOL_FRAME_MAX)
        return 0;
    memset(out, 0, EAPOL_OFF_DATA);
    out[0] = 1;                         /* 802.1X-2001: what every AP accepts */
    out[1] = 3;                         /* EAPOL-Key */
    put16(out + 2, (uint16_t)(total - EAPOL_HEADER));
    out[4] = 2;                         /* RSN key descriptor */
    put16(out + EAPOL_OFF_INFO, info);
    put16(out + EAPOL_OFF_KEY_LEN, key_length);
    for (int i = 0; i < 8; i++)
        out[EAPOL_OFF_REPLAY + i] = (uint8_t)(replay >> (56 - 8 * i));
    if (nonce != NULL)
        memcpy(out + EAPOL_OFF_NONCE, nonce, WPA_NONCE_LEN);
    put16(out + EAPOL_OFF_DATA_LEN, (uint16_t)data_length);
    if (data_length > 0)
        memcpy(out + EAPOL_OFF_DATA, data, data_length);
    if (kck != NULL)
        wpa_eapol_mic(kck, out, total, out + EAPOL_OFF_MIC);
    return total;
}

bool eapol_check_mic(uint8_t *frame, size_t length, const uint8_t kck[16])
{
    if (length < EAPOL_OFF_DATA)
        return false;
    uint8_t received[WPA_MIC_LEN], computed[WPA_MIC_LEN];
    memcpy(received, frame + EAPOL_OFF_MIC, WPA_MIC_LEN);
    memset(frame + EAPOL_OFF_MIC, 0, WPA_MIC_LEN);
    /* Only the EAPOL frame itself counts, not padding after it. */
    size_t total = EAPOL_HEADER + get16(frame + 2);
    if (total > length)
        total = length;
    wpa_eapol_mic(kck, frame, total, computed);
    memcpy(frame + EAPOL_OFF_MIC, received, WPA_MIC_LEN);
    return constant_time_equal(received, computed, WPA_MIC_LEN);
}

bool eapol_parse_key_data(const uint8_t *data, size_t length, uint8_t *gtk, size_t *gtk_length,
                          unsigned *gtk_id, const uint8_t **rsn_ie)
{
    bool found_gtk = false;
    if (rsn_ie != NULL)
        *rsn_ie = NULL;
    size_t at = 0;
    while (at + 2 <= length) {
        uint8_t id = data[at];
        size_t n = data[at + 1];
        if (id == 0xDD && n == 0)
            break;                      /* the padding of the key wrap */
        if (at + 2 + n > length)
            return false;
        const uint8_t *e = data + at;
        if (id == 48 && rsn_ie != NULL && *rsn_ie == NULL) {
            *rsn_ie = e;
        } else if (id == 0xDD && n >= 6 && e[2] == 0x00 && e[3] == 0x0F && e[4] == 0xAC &&
                   e[5] == 0x01) {
            /* GTK KDE: 00-0F-AC 1, key id byte, reserved byte, the key. */
            size_t key = n - 6;
            if (key < 16 || key > WPA_GTK_MAX)
                return false;
            if (gtk != NULL)
                memcpy(gtk, e + 8, key);
            if (gtk_length != NULL)
                *gtk_length = key;
            if (gtk_id != NULL)
                *gtk_id = e[6] & 3;
            found_gtk = true;
        }
        at += 2 + n;
    }
    (void)found_gtk;
    return true;
}
