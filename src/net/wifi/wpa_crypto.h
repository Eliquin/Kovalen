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
 *      with the TK, a 48-bit packet number (PN) that never repeats (nor
 *      wraps: a key nearly used up is replaced, ccmp_next_pn), and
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

/* The pairwise keys the handshake made (netk installs them: the kernel
 * encrypts with the TK and keeps the KCK and KEK for a restarted netk). */
struct wpa_ptk {
    uint8_t kck[WPA_KCK_LEN];
    uint8_t kek[WPA_KEK_LEN];
    uint8_t tk[WPA_TK_LEN];
};

/*
 * CCMP (IEEE 802.11-2020 12.5.3), with its whole contract checked here -
 * the caller may pass what a stranger sent:
 *
 *   header       the 802.11 MAC header, exactly as long as its frame
 *                control field says (24, 26 with QoS, 30 with four
 *                addresses, 32 with both: wlan_header_length), Protected
 *                bit already set. Anything else is refused.
 *   packet number (PN)  48 bits, 1..CCMP_PN_MAX; never repeated under one
 *                key, so it never wraps (ccmp_next_pn).
 *   key id       0..3.
 *   plaintext    at most CCMP_PLAIN_MAX bytes (the largest MSDU 802.11
 *                allows; Kovalen never asks for A-MSDU), may be empty.
 *   out / plain  with their capacity; never overlapping the input.
 *
 * ccmp_encrypt writes the CCMP header + ciphertext + MIC (plain_size + 16
 * bytes) to `out` and returns that length, or -EINVAL (a bad argument)
 * or -ENOSPC (`out` too small); on an error nothing is written.
 *
 * ccmp_decrypt takes those bytes and writes the plaintext (size - 16
 * bytes) to `plain`; true only when everything checks and the MIC
 * matches. On EVERY false - a bad length or header, a forged or damaged
 * frame, the wrong key - all of plain[0..plain_capacity) is wiped, so no
 * byte of an unauthenticated frame (or of an earlier frame) is left
 * there, and *pn is not touched. (One exception: a `plain` that overlaps
 * the input is refused without being wiped - wiping it would change the
 * caller's input; no caller does that.) On true *pn (if not NULL) is the
 * frame's packet number.
 */
#define CCMP_PN_MAX     ((1ull << 48) - 1)
#define CCMP_PLAIN_MAX  2304
#define CCMP_KEY_ID_MAX 3
int  ccmp_encrypt(const uint8_t tk[WPA_TK_LEN], uint64_t pn, unsigned key_id,
                  const uint8_t *header, size_t header_size, const uint8_t *plain,
                  size_t plain_size, uint8_t *out, size_t out_capacity);
bool ccmp_decrypt(const uint8_t tk[WPA_TK_LEN], const uint8_t *header, size_t header_size,
                  const uint8_t *data, size_t size, uint8_t *plain, size_t plain_capacity,
                  uint64_t *pn);

/* The packet number stored in a CCMP header (always <= CCMP_PN_MAX). */
uint64_t ccmp_header_pn(const uint8_t ccmp_header[CCMP_HDR_LEN]);

/*
 * The sender's next packet number. *last is the last one used under the
 * key (0: none yet). CCMP_PN_OK: *next is the one to use (and *last is
 * moved on). CCMP_PN_RENEW: the same, and the key is nearly used up -
 * at most CCMP_PN_MAX - CCMP_PN_RENEW_AT numbers are left: get a new
 * key now. CCMP_PN_EXHAUSTED: none is left (the last used was
 * CCMP_PN_MAX): nothing more may be sent under this key, and *last stays.
 * A packet number past CCMP_PN_MAX - which the 48-bit field would wrap
 * to a small, long used one, reusing CCM's key stream - is never given.
 */
#define CCMP_PN_RENEW_AT (CCMP_PN_MAX - (1ull << 16))
enum ccmp_pn_step { CCMP_PN_OK, CCMP_PN_RENEW, CCMP_PN_EXHAUSTED };
enum ccmp_pn_step ccmp_next_pn(uint64_t *last, uint64_t *next);

#endif
