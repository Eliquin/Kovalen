/*
 * wpa_keys.h - the key arithmetic of the WPA2 4-way handshake (IEEE
 * 802.11-2020 12.7.1): the PRF, the PTK from the PMK and both nonces, and
 * the EAPOL-Key MIC. netk's only; the kernel keeps the PMK (from the
 * passphrase) and CCMP.
 */
#ifndef NETK_WPA_KEYS_H
#define NETK_WPA_KEYS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define WPA_PMK_LEN    32
#define WPA_NONCE_LEN  32
#define WPA_KCK_LEN    16
#define WPA_KEK_LEN    16
#define WPA_TK_LEN     16
#define WPA_MIC_LEN    16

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

#endif
