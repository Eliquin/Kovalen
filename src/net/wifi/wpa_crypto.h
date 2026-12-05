/*
 * wpa_crypto.h - the key arithmetic of WPA2-Personal, and CCMP.
 *
 * HOW WPA2-PERSONAL TURNS A PASSWORD INTO ENCRYPTED FRAMES
 *   1. PMK  = PBKDF2-HMAC-SHA-1(passphrase, SSID, 4096 rounds, 32 bytes).
 *      The "pairwise master key". Slow on purpose; computed once per
 *      network and stored (the passphrase itself is never stored).
 *   2. The 4-way handshake: the access point (AP) and the station each
 *      pick a random 32-byte nonce (ANonce, SNonce) and send it to the
 *      other. Both then compute
 *        PTK = PRF-384(PMK, "Pairwise key expansion",
 *                      min(AA,SPA) || max(AA,SPA) ||
 *                      min(ANonce,SNonce) || max(ANonce,SNonce))
 *      and split it into KCK (signs handshake messages), KEK (unwraps the
 *      group key the AP sends) and TK (encrypts unicast frames).
 *      The handshake messages are EAPOL-Key frames signed with
 *      HMAC-SHA-1(KCK) cut to 16 bytes (the "MIC"): a station that knows
 *      a wrong password produces a wrong MIC, and the AP stops.
 *   3. Every data frame is then encrypted with CCMP: AES-128 in CCM mode
 *      with the TK, a 48-bit packet number (PN) that never repeats, and
 *      an 8-byte MIC over the frame and the parts of its header that
 *      must not change (the "AAD").
 *
 * Everything here is pure computation: tested with the standards' vectors
 * in wpa_crypto_test.c.
 */
#ifndef NET_WIFI_WPA_CRYPTO_H
#define NET_WIFI_WPA_CRYPTO_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define WPA_PMK_LEN    32
#define WPA_NONCE_LEN  32
#define WPA_KCK_LEN    16
#define WPA_KEK_LEN    16
#define WPA_TK_LEN     16
#define WPA_MIC_LEN    16
#define CCMP_HDR_LEN   8                /* PN and key id, after the 802.11 header */
#define CCMP_MIC_LEN   8                /* after the encrypted body */

/* PMK from a passphrase of 8..63 printable characters; or from 64 hex
 * digits (a raw PSK). Returns false for anything else. */
bool wpa_passphrase_to_pmk(const char *passphrase, const uint8_t *ssid, size_t ssid_len,
                           uint8_t pmk[WPA_PMK_LEN]);

/* IEEE 802.11 PRF-n on HMAC-SHA-1: HMAC(K, label || 0 || data || i). */
void wpa_prf_sha1(const uint8_t *key, size_t key_len, const char *label,
                  const uint8_t *data, size_t data_len, uint8_t *out, size_t out_len);

struct wpa_ptk {
    uint8_t kck[WPA_KCK_LEN];
    uint8_t kek[WPA_KEK_LEN];
    uint8_t tk[WPA_TK_LEN];
};

void wpa_derive_ptk(const uint8_t pmk[WPA_PMK_LEN], const uint8_t aa[6],
                    const uint8_t spa[6], const uint8_t anonce[WPA_NONCE_LEN],
                    const uint8_t snonce[WPA_NONCE_LEN], struct wpa_ptk *ptk);

/* The MIC of an EAPOL-Key frame (its MIC field must be zero while this
 * runs): HMAC-SHA-1-128, "key descriptor version 2". */
void wpa_eapol_mic(const uint8_t kck[WPA_KCK_LEN], const uint8_t *frame, size_t size,
                   uint8_t mic[WPA_MIC_LEN]);

/*
 * CCMP. `header` is the 802.11 MAC header (24..32 bytes, with the
 * Protected bit already set). encrypt writes CCMP header + ciphertext +
 * MIC (plain_size + 16 bytes) to `out`. decrypt takes those bytes and
 * writes the plaintext (size - 16 bytes); it returns false when the MIC
 * does not match - a forged or damaged frame, or the wrong key - and
 * sets *pn to the frame's packet number when it is not NULL.
 */
void ccmp_encrypt(const uint8_t tk[WPA_TK_LEN], uint64_t pn, unsigned key_id,
                  const uint8_t *header, size_t header_size, const uint8_t *plain,
                  size_t plain_size, uint8_t *out);
bool ccmp_decrypt(const uint8_t tk[WPA_TK_LEN], const uint8_t *header, size_t header_size,
                  const uint8_t *data, size_t size, uint8_t *plain, uint64_t *pn);

/* The packet number and key id stored in a CCMP header. */
uint64_t ccmp_header_pn(const uint8_t ccmp_header[CCMP_HDR_LEN]);

#endif
