/*
 * wpa_crypto_test.c - the WPA2 key hierarchy and CCMP against known answers:
 * IEEE 802.11 annex J (PSK and PRF vectors, as also used by hostapd's own
 * tests) and annex J.6.4 / M.6.4 (a CCMP-encrypted frame). Where the
 * standard has no vector (the PTK split, a QoS frame) the answer was
 * computed with independent implementations (Python's hashlib/hmac and
 * the "cryptography" package) and is written here.
 */
#include <stdint.h>
#include "net/wifi/wpa_crypto.h"
#include "lib/string.h"
#include "test/ktest.h"

static void hex(const uint8_t *bytes, size_t n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    out[2 * n] = '\0';
}

static size_t unhex(const char *text, uint8_t *out)
{
    size_t n = 0;
    while (text[0] && text[1]) {
        int v = 0;
        for (int i = 0; i < 2; i++) {
            char c = text[i];
            v = v * 16 + (c >= 'a' ? c - 'a' + 10 : c - '0');
        }
        out[n++] = (uint8_t)v;
        text += 2;
    }
    return n;
}

KTEST(wpa_psk_known_answers)
{
    uint8_t pmk[WPA_PMK_LEN];
    char h[2 * WPA_PMK_LEN + 1];

    KCHECK(wpa_passphrase_to_pmk("password", (const uint8_t *)"IEEE", 4, pmk));
    hex(pmk, sizeof pmk, h);
    KCHECK_STR_EQ(h, "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e");

    KCHECK(wpa_passphrase_to_pmk("ThisIsAPassword", (const uint8_t *)"ThisIsASSID", 11, pmk));
    hex(pmk, sizeof pmk, h);
    KCHECK_STR_EQ(h, "0dc0d6eb90555ed6419756b9a15ec3e3209b63df707dd508d14581f8982721af");

    KCHECK(wpa_passphrase_to_pmk("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                                 (const uint8_t *)"ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ", 32, pmk));
    hex(pmk, sizeof pmk, h);
    KCHECK_STR_EQ(h, "becb93866bb8c3832cb777c2f559807c8c59afcb6eae734885001300a981cc62");

    /* 64 hex digits are the PSK itself. */
    KCHECK(wpa_passphrase_to_pmk(
        "becb93866bb8c3832cb777c2f559807c8c59afcb6eae734885001300a981cc62",
        (const uint8_t *)"x", 1, pmk));
    hex(pmk, sizeof pmk, h);
    KCHECK_STR_EQ(h, "becb93866bb8c3832cb777c2f559807c8c59afcb6eae734885001300a981cc62");

    /* Too short, too long, not printable, no SSID. */
    KCHECK(!wpa_passphrase_to_pmk("short", (const uint8_t *)"IEEE", 4, pmk));
    KCHECK(!wpa_passphrase_to_pmk("0123456789012345678901234567890123456789012345678901234567890123x",
                                  (const uint8_t *)"IEEE", 4, pmk));
    KCHECK(!wpa_passphrase_to_pmk("pass\tword", (const uint8_t *)"IEEE", 4, pmk));
    KCHECK(!wpa_passphrase_to_pmk("password", (const uint8_t *)"", 0, pmk));
}

KTEST(wpa_prf_sha1_known_answers)
{
    uint8_t out[64], key[20];
    char h[129];

    memset(key, 0x0b, sizeof key);
    wpa_prf_sha1(key, 20, "prefix", (const uint8_t *)"Hi There", 8, out, 64);
    hex(out, 64, h);
    KCHECK_STR_EQ(h, "bcd4c650b30b9684951829e0d75f9d54b862175ed9f00606e17d8da35402ffee"
                     "75df78c3d31e0f889f012120c0862beb67753e7439ae242edb8373698356cf5a");

    wpa_prf_sha1((const uint8_t *)"Jefe", 4, "prefix",
                 (const uint8_t *)"what do ya want for nothing?", 28, out, 64);
    hex(out, 64, h);
    KCHECK_STR_EQ(h, "51f4de5b33f249adf81aeb713a3c20f4fe631446fabdfa58244759ae58ef9009"
                     "a99abf4eac2ca5fa87e692c440eb40023e7babb206d61de7b92f41529092b8fc");

    uint8_t data[50];
    memset(key, 0xaa, sizeof key);
    memset(data, 0xdd, sizeof data);
    wpa_prf_sha1(key, 20, "prefix", data, sizeof data, out, 64);
    hex(out, 64, h);
    KCHECK_STR_EQ(h, "e1ac546ec4cb636f9976487be5c86be17a0252ca5d8d8df12cfb0473525249ce"
                     "9dd8d177ead710bc9b590547239107aef7b4abd43d87f0a68f1cbd9e2b6f7607");
}

KTEST(wpa_ptk_and_eapol_mic)
{
    uint8_t pmk[WPA_PMK_LEN], aa[6], spa[6], anonce[32], snonce[32];
    char h[97];
    KCHECK(wpa_passphrase_to_pmk("password", (const uint8_t *)"IEEE", 4, pmk));
    unhex("020000000001", aa);
    unhex("000c4182b255", spa);
    for (int i = 0; i < 32; i++) {
        anonce[i] = (uint8_t)(0x80 + i);
        snonce[i] = (uint8_t)(0x10 + i);
    }
    struct wpa_ptk ptk, other;
    wpa_derive_ptk(pmk, aa, spa, anonce, snonce, &ptk);
    hex((const uint8_t *)&ptk, sizeof ptk, h);
    KCHECK_STR_EQ(h, "3c085377e6ceab84ea92bc2920e85580"      /* KCK */
                     "6b7d25048ee670b082c523ad084a592b"      /* KEK */
                     "9b5b8ac2fc95274bc304efb6790980cf");    /* TK  */

    /* The AP computes the same keys with the roles the other way round. */
    wpa_derive_ptk(pmk, spa, aa, snonce, anonce, &other);
    KCHECK(memcmp(&ptk, &other, sizeof ptk) == 0);

    uint8_t frame[100] = { 0 }, mic[WPA_MIC_LEN];
    unhex("0103005f02010a0000000000000000000100", frame);
    for (int i = 0; i < 32; i++)
        frame[18 + i] = (uint8_t)i;
    wpa_eapol_mic(ptk.kck, frame, sizeof frame, mic);
    hex(mic, sizeof mic, h);
    KCHECK_STR_EQ(h, "d30549413cd60d1969cd0bcffe515956");
}

KTEST(ccmp_ieee_vector)
{
    /* IEEE 802.11 annex: a data frame with PN 0xB5039776E70C. */
    uint8_t tk[16], header[24], plain[20], out[36], back[20];
    char h[80];
    unhex("c97c1f67ce371185514a8a19f2bdd52f", tk);
    unhex("0848c32c0fd2e128a57c5030f1844408abaea5b8fcba8033", header);
    unhex("f8ba1a55d02f85ae967bb62fb6cda8eb7e78a050", plain);
    ccmp_encrypt(tk, 0xB5039776E70CULL, 0, header, 24, plain, 20, out);
    hex(out, 8, h);
    KCHECK_STR_EQ(h, "0ce70020769703b5");
    hex(out + 8, 20, h);
    KCHECK_STR_EQ(h, "f3d0a2fe9a3dbf2342a643e43246e80c3c04d019");
    hex(out + 28, 8, h);
    KCHECK_STR_EQ(h, "7845ce0b16f97623");

    uint64_t pn = 0;
    KCHECK(ccmp_decrypt(tk, header, 24, out, 36, back, &pn));
    KCHECK(memcmp(back, plain, 20) == 0);
    KCHECK_EQ(pn, 0xB5039776E70CULL);

    /* A retransmission (Retry bit set) still decrypts: the bit is masked. */
    header[1] |= 0x08;
    KCHECK(ccmp_decrypt(tk, header, 24, out, 36, back, NULL));
    /* But a changed address, body byte or MIC byte does not. */
    header[4] ^= 1;
    KCHECK(!ccmp_decrypt(tk, header, 24, out, 36, back, NULL));
    header[4] ^= 1;
    out[10] ^= 0x40;
    KCHECK(!ccmp_decrypt(tk, header, 24, out, 36, back, NULL));
    for (int i = 0; i < 20; i++)
        KCHECK_EQ(back[i], 0);
    out[10] ^= 0x40;
    out[35] ^= 1;
    KCHECK(!ccmp_decrypt(tk, header, 24, out, 36, back, NULL));
    KCHECK(!ccmp_decrypt(tk, header, 24, out, 12, back, NULL));
}

KTEST(ccmp_qos_frame)
{
    uint8_t tk[16], header[26], out[44 + 16], back[44];
    char h[2 * sizeof out + 1];
    /* Fixed test data (the expected bytes below come from it): it keeps
     * the system's old name. */
    const char *plain = "LearnOS QoS data frame, TID 5, through CCMP.";
    unhex("c97c1f67ce371185514a8a19f2bdd52f", tk);
    unhex("884900000fd2e128a57c5030f1844408abaea5b8fcba12342500", header);
    ccmp_encrypt(tk, 0x0102030405ULL, 0, header, 26, (const uint8_t *)plain, 44, out);
    hex(out, 8, h);
    KCHECK_STR_EQ(h, "0504002003020100");
    hex(out + 8, 52, h);
    KCHECK_STR_EQ(h, "2be1bd676a09c51e94607dcaedec223d4c8b0ad167f4b97c8cb9c58a8359e655"
                     "62ebdae71106c8a114137382dd4b9746d252e6a1");
    KCHECK(ccmp_decrypt(tk, header, 26, out, sizeof out, back, NULL));
    KCHECK(memcmp(back, plain, 44) == 0);
    /* The TID is part of the nonce: a frame moved to another TID fails. */
    header[24] = 6;
    KCHECK(!ccmp_decrypt(tk, header, 26, out, sizeof out, back, NULL));
}
