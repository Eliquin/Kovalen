/*
 * wpa_keys.c - the PRF, the PTK and the EAPOL-Key MIC. See wpa_keys.h.
 * (Moved from the kernel's src/net/wifi/wpa_crypto.c with the handshake.)
 */
#include "wpa_keys.h"
#include "lib/sha1.h"
#include "lib/sha256.h"                 /* secure_zero */
#include "lib/string.h"

void wpa_prf_sha1(const uint8_t *key, size_t key_len, const char *label,
                  const uint8_t *data, size_t data_len, uint8_t *out, size_t out_len)
{
    uint8_t zero = 0, counter = 0, block[SHA1_SIZE];
    const void *pieces[4] = { label, &zero, data, &counter };
    size_t sizes[4] = { strlen(label), 1, data_len, 1 };
    while (out_len > 0) {
        hmac_sha1_vector(key, key_len, 4, pieces, sizes, block);
        size_t n = out_len < SHA1_SIZE ? out_len : SHA1_SIZE;
        memcpy(out, block, n);
        out += n;
        out_len -= n;
        counter++;
    }
    secure_zero(block, sizeof block);
}

void wpa_derive_ptk(const uint8_t pmk[WPA_PMK_LEN], const uint8_t aa[6],
                    const uint8_t spa[6], const uint8_t anonce[WPA_NONCE_LEN],
                    const uint8_t snonce[WPA_NONCE_LEN], struct wpa_ptk *ptk)
{
    uint8_t data[6 + 6 + WPA_NONCE_LEN + WPA_NONCE_LEN];
    bool aa_first = memcmp(aa, spa, 6) < 0;
    memcpy(data, aa_first ? aa : spa, 6);
    memcpy(data + 6, aa_first ? spa : aa, 6);
    bool anonce_first = memcmp(anonce, snonce, WPA_NONCE_LEN) < 0;
    memcpy(data + 12, anonce_first ? anonce : snonce, WPA_NONCE_LEN);
    memcpy(data + 44, anonce_first ? snonce : anonce, WPA_NONCE_LEN);
    uint8_t out[WPA_KCK_LEN + WPA_KEK_LEN + WPA_TK_LEN];
    wpa_prf_sha1(pmk, WPA_PMK_LEN, "Pairwise key expansion", data, sizeof data, out,
                 sizeof out);
    memcpy(ptk->kck, out, WPA_KCK_LEN);
    memcpy(ptk->kek, out + WPA_KCK_LEN, WPA_KEK_LEN);
    memcpy(ptk->tk, out + WPA_KCK_LEN + WPA_KEK_LEN, WPA_TK_LEN);
    secure_zero(out, sizeof out);
}

void wpa_eapol_mic(const uint8_t kck[WPA_KCK_LEN], const uint8_t *frame, size_t size,
                   uint8_t mic[WPA_MIC_LEN])
{
    uint8_t full[SHA1_SIZE];
    hmac_sha1(kck, WPA_KCK_LEN, frame, size, full);
    memcpy(mic, full, WPA_MIC_LEN);
    secure_zero(full, sizeof full);
}
