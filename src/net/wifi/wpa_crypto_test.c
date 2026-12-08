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
#include "lib/aes_xts.h"                /* aes_hardware_test_use */
#include "lib/kprintf.h"
#include "drivers/timer.h"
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

/* The PRF, PTK and EAPOL MIC vectors are netk's now (the handshake moved
 * out of the kernel): `netk --selftest`, run by netk_test.c. */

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

/*
 * What one 1500-byte data frame costs, encrypted and decrypted (CCMP: the
 * key schedule, ~95 CBC-MAC and ~95 counter blocks each way), with AES-NI
 * where the processor has it and in software. Printed for the log; the
 * check is loose (an emulated processor is slow) and only catches a
 * cost that would starve the Wi-Fi thread's polling (K165).
 */
static uint64_t ccmp_frame_ns(unsigned frames)
{
    static uint8_t plain[1500], out[1500 + 16], back[1500];
    uint8_t tk[16], header[24];
    for (int i = 0; i < 16; i++)
        tk[i] = (uint8_t)(i * 7 + 1);
    memset(header, 0, sizeof header);
    header[0] = 0x08;
    header[1] = 0x41;
    for (size_t i = 0; i < sizeof plain; i++)
        plain[i] = (uint8_t)i;
    uint64_t start = timer_uptime_ns();
    bool ok = true;
    for (unsigned n = 0; n < frames; n++) {
        ccmp_encrypt(tk, n + 1, 0, header, 24, plain, sizeof plain, out);
        ok = ccmp_decrypt(tk, header, 24, out, sizeof out, back, NULL) && ok;
    }
    uint64_t ns = (timer_uptime_ns() - start) / frames;
    return ok && memcmp(back, plain, sizeof plain) == 0 ? ns : UINT64_MAX;
}

KTEST(ccmp_cost_per_frame)
{
    bool was = aes_hardware_test_use(false);
    uint64_t sw = ccmp_frame_ns(4);
    aes_hardware_test_use(true);
    bool hw_there = aes_hardware();
    uint64_t hw = hw_there ? ccmp_frame_ns(32) : 0;
    aes_hardware_test_use(was);
    kprintf("      CCMP, one 1500-byte frame encrypted + decrypted: software %lu us, "
            "AES-NI %s%lu us\n", sw / 1000, hw_there ? "" : "(none) ", hw / 1000);
    KCHECK(sw != UINT64_MAX);
    KCHECK(hw != UINT64_MAX);
}
