/*
 * wpa_crypto.c - PMK, PRF, PTK, EAPOL MIC and CCMP. See wpa_crypto.h.
 *
 * References: IEEE 802.11-2020 sections 12.7.1 (PRF and key hierarchy),
 * 12.5.3 (CCMP) and annex J (test vectors); RFC 3610 (CCM).
 */
#include "net/wifi/wpa_crypto.h"
#include "lib/aes.h"
#include "lib/sha1.h"
#include "lib/sha256.h"                 /* secure_zero, constant_time_equal */
#include "lib/string.h"

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

bool wpa_passphrase_to_pmk(const char *passphrase, const uint8_t *ssid, size_t ssid_len,
                           uint8_t pmk[WPA_PMK_LEN])
{
    size_t n = strnlen(passphrase, 65);
    if (n == 64) {
        for (int i = 0; i < 32; i++) {
            int hi = hex_value(passphrase[2 * i]), lo = hex_value(passphrase[2 * i + 1]);
            if (hi < 0 || lo < 0) {
                secure_zero(pmk, WPA_PMK_LEN);
                return false;
            }
            pmk[i] = (uint8_t)(hi << 4 | lo);
        }
        return true;
    }
    if (n < 8 || n > 63 || ssid_len == 0 || ssid_len > 32)
        return false;
    for (size_t i = 0; i < n; i++)
        if (passphrase[i] < 32 || passphrase[i] > 126)
            return false;
    pbkdf2_sha1(passphrase, n, ssid, ssid_len, 4096, pmk, WPA_PMK_LEN);
    return true;
}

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

/* ---- CCMP ------------------------------------------------------------------ */

/*
 * The nonce and the AAD (IEEE 802.11 12.5.3.3.3-4). The AAD is the header
 * with the bits that may change in flight (retry, power management, more
 * data, the data subtype, the sequence number) set to zero, so a frame
 * retransmitted with Retry=1 still checks.
 */
static size_t build_aad_nonce(const uint8_t *h, size_t header_size, const uint8_t pn[6],
                              uint8_t aad[32], uint8_t nonce[13])
{
    uint8_t fc0 = h[0], fc1 = h[1];
    bool data = (fc0 & 0x0c) == 0x08;
    bool qos = data && (fc0 & 0x80);
    bool a4 = (fc1 & 0x03) == 0x03;
    size_t n = 0;
    aad[n++] = data ? (uint8_t)(fc0 & 0x8f) : fc0;
    uint8_t m1 = (uint8_t)((fc1 & ~(0x08 | 0x10 | 0x20)) | 0x40);
    if (qos)
        m1 &= (uint8_t)~0x80;
    aad[n++] = m1;
    memcpy(aad + n, h + 4, 18);          /* A1, A2, A3 */
    n += 18;
    aad[n++] = h[22] & 0x0f;             /* fragment number only */
    aad[n++] = 0;
    size_t at = 24;
    if (a4 && header_size >= at + 6) {
        memcpy(aad + n, h + at, 6);
        n += 6;
        at += 6;
    }
    uint8_t priority = 0;
    if (qos && header_size >= at + 2) {
        priority = h[at] & 0x0f;
        aad[n++] = priority;
        aad[n++] = 0;
    }
    nonce[0] = priority;
    memcpy(nonce + 1, h + 10, 6);        /* A2, the transmitter */
    for (int i = 0; i < 6; i++)
        nonce[7 + i] = pn[5 - i];        /* PN5 first */
    return n;
}

/* CBC-MAC (the CCM "T") over B0, the AAD and the plaintext. */
static void ccm_mac(const struct aes128 *aes, const uint8_t nonce[13], const uint8_t *aad,
                    size_t aad_size, const uint8_t *plain, size_t size,
                    uint8_t mac[AES_BLOCK])
{
    uint8_t x[AES_BLOCK];
    x[0] = 0x59;                         /* AAD present, M = 8, L = 2 */
    memcpy(x + 1, nonce, 13);
    x[14] = (uint8_t)(size >> 8);
    x[15] = (uint8_t)size;
    aes128_encrypt(aes, x, x);

    uint8_t block[AES_BLOCK + 32];
    size_t used = 0;
    block[used++] = (uint8_t)(aad_size >> 8);
    block[used++] = (uint8_t)aad_size;
    memcpy(block + used, aad, aad_size);
    used += aad_size;
    for (size_t off = 0; off < used; off += AES_BLOCK) {
        for (int i = 0; i < AES_BLOCK; i++)
            x[i] ^= off + (size_t)i < used ? block[off + (size_t)i] : 0;
        aes128_encrypt(aes, x, x);
    }
    for (size_t off = 0; off < size; off += AES_BLOCK) {
        for (int i = 0; i < AES_BLOCK; i++)
            x[i] ^= off + (size_t)i < size ? plain[off + (size_t)i] : 0;
        aes128_encrypt(aes, x, x);
    }
    memcpy(mac, x, AES_BLOCK);
    secure_zero(x, sizeof x);
}

/* Counter mode: block i of the key stream is AES(01 || nonce || i). */
static void ccm_ctr(const struct aes128 *aes, const uint8_t nonce[13], uint16_t counter,
                    uint8_t out[AES_BLOCK])
{
    uint8_t a[AES_BLOCK];
    a[0] = 0x01;
    memcpy(a + 1, nonce, 13);
    a[14] = (uint8_t)(counter >> 8);
    a[15] = (uint8_t)counter;
    aes128_encrypt(aes, a, out);
}

static void ccm_crypt(const struct aes128 *aes, const uint8_t nonce[13], const uint8_t *in,
                      size_t size, uint8_t *out)
{
    uint8_t s[AES_BLOCK];
    uint16_t counter = 1;
    for (size_t off = 0; off < size; off += AES_BLOCK, counter++) {
        ccm_ctr(aes, nonce, counter, s);
        size_t n = size - off < AES_BLOCK ? size - off : AES_BLOCK;
        for (size_t i = 0; i < n; i++)
            out[off + i] = in[off + i] ^ s[i];
    }
    secure_zero(s, sizeof s);
}

uint64_t ccmp_header_pn(const uint8_t c[CCMP_HDR_LEN])
{
    return (uint64_t)c[0] | (uint64_t)c[1] << 8 | (uint64_t)c[4] << 16 |
           (uint64_t)c[5] << 24 | (uint64_t)c[6] << 32 | (uint64_t)c[7] << 40;
}

void ccmp_encrypt(const uint8_t tk[WPA_TK_LEN], uint64_t pn, unsigned key_id,
                  const uint8_t *header, size_t header_size, const uint8_t *plain,
                  size_t plain_size, uint8_t *out)
{
    uint8_t p[6];
    for (int i = 0; i < 6; i++)
        p[i] = (uint8_t)(pn >> (8 * i));
    /* CCMP header: PN0 PN1 rsvd (ExtIV | KeyId) PN2 PN3 PN4 PN5 */
    out[0] = p[0];
    out[1] = p[1];
    out[2] = 0;
    out[3] = (uint8_t)(0x20 | (key_id & 3) << 6);
    out[4] = p[2];
    out[5] = p[3];
    out[6] = p[4];
    out[7] = p[5];

    struct aes128 aes;
    aes128_init(&aes, tk);
    uint8_t aad[32], nonce[13], mac[AES_BLOCK], s0[AES_BLOCK];
    size_t aad_size = build_aad_nonce(header, header_size, p, aad, nonce);
    ccm_mac(&aes, nonce, aad, aad_size, plain, plain_size, mac);
    ccm_crypt(&aes, nonce, plain, plain_size, out + CCMP_HDR_LEN);
    ccm_ctr(&aes, nonce, 0, s0);
    for (int i = 0; i < CCMP_MIC_LEN; i++)
        out[CCMP_HDR_LEN + plain_size + (size_t)i] = mac[i] ^ s0[i];
    secure_zero(&aes, sizeof aes);
    secure_zero(mac, sizeof mac);
    secure_zero(s0, sizeof s0);
}

bool ccmp_decrypt(const uint8_t tk[WPA_TK_LEN], const uint8_t *header, size_t header_size,
                  const uint8_t *data, size_t size, uint8_t *plain, uint64_t *pn)
{
    if (size < CCMP_HDR_LEN + CCMP_MIC_LEN || !(data[3] & 0x20))
        return false;
    size_t plain_size = size - CCMP_HDR_LEN - CCMP_MIC_LEN;
    uint64_t number = ccmp_header_pn(data);
    uint8_t p[6];
    for (int i = 0; i < 6; i++)
        p[i] = (uint8_t)(number >> (8 * i));

    struct aes128 aes;
    aes128_init(&aes, tk);
    uint8_t aad[32], nonce[13], mac[AES_BLOCK], s0[AES_BLOCK], mic[CCMP_MIC_LEN];
    size_t aad_size = build_aad_nonce(header, header_size, p, aad, nonce);
    ccm_crypt(&aes, nonce, data + CCMP_HDR_LEN, plain_size, plain);
    ccm_mac(&aes, nonce, aad, aad_size, plain, plain_size, mac);
    ccm_ctr(&aes, nonce, 0, s0);
    for (int i = 0; i < CCMP_MIC_LEN; i++)
        mic[i] = mac[i] ^ s0[i];
    bool ok = constant_time_equal(mic, data + CCMP_HDR_LEN + plain_size, CCMP_MIC_LEN);
    if (!ok)
        secure_zero(plain, plain_size);
    else if (pn)
        *pn = number;
    secure_zero(&aes, sizeof aes);
    secure_zero(mac, sizeof mac);
    secure_zero(s0, sizeof s0);
    return ok;
}
