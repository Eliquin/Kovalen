/*
 * fuzz_ccmp.c - CCMP, the encryption of Wi-Fi data frames, which stays in
 * the kernel (src/net/wifi/wpa_crypto.c) (tools/fuzz/net).
 *
 * The first bytes pick the 802.11 header's length (20-33 bytes: wrong
 * ones too), the output's capacity and a key id; the rest is a protected
 * data frame: that header, the CCMP header, ciphertext and MIC, for
 * ccmp_decrypt. Anything not made with the key must be refused - with
 * the whole output wiped, the packet number untouched, nothing written
 * past the capacity (wpa_crypto.h's contract). Then the round trip: the
 * same bytes, encrypted by us with the chosen arguments, must be refused
 * exactly when the contract says, and otherwise decrypt to what went in,
 * with the packet number and key id we gave - and fail with one bit
 * changed.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "net/wifi/wpa_crypto.h"
#include "net/wifi/ieee80211.h"
#include "lib/errno.h"

const char *fuzz_target_name = "ccmp";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "ccmp: broken promise: %s\n", #c); abort(); } } while (0)

static const uint8_t tk[16] = "tk--for-fuzzing";

static bool all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0)
            return false;
    return true;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 3)
        return 0;
    /* The first bytes choose the lengths and the arguments; the rest is
     * the frame (header + CCMP header + ciphertext + MIC). */
    size_t header = 20 + data[0] % 14;              /* 20..33: wrong ones too */
    size_t capacity = (size_t)data[1] << 4;         /* 0..4080 bytes of output */
    unsigned key_id = data[2] & 7;                  /* 0..7: 4..7 refused     */
    data += 3;
    size -= 3;
    if (size < header)
        return 0;
    static uint8_t plain[4096];
    memset(plain, 0xA5, sizeof plain);
    uint64_t pn = 12345;
    bool ok = ccmp_decrypt(tk, data, header, data + header, size - header, plain, capacity,
                           &pn);
    if (!ok) {
        /* The contract: every refusal leaves nothing in the output. */
        CHECK(all_zero(plain, capacity));
        CHECK(pn == 12345);
    } else {
        CHECK(size - header >= 16 && size - header - 16 <= capacity);
        CHECK(pn <= CCMP_PN_MAX);
    }
    CHECK(plain[capacity] == 0xA5);                 /* never past the capacity */

    /* The round trip, with whatever arguments the input chose. */
    size_t body = size - header;
    if (body > CCMP_PLAIN_MAX + 8)
        body = CCMP_PLAIN_MAX + 8;
    static uint8_t sealed[CCMP_PLAIN_MAX + 64], back[CCMP_PLAIN_MAX + 64];
    /* Mostly a number well inside the 48 bits; with bit 3 of the third
     * byte, the last one there is or the first one past it. */
    uint64_t number = (uint64_t)data[0] << 40 | (uint64_t)size;
    if (data[-1] & 8)
        number = CCMP_PN_MAX + (size & 1);
    size_t out_capacity = capacity < sizeof sealed ? capacity : sizeof sealed;
    int n = ccmp_encrypt(tk, number, key_id, data, header, data + header, body, sealed,
                         out_capacity);
    bool header_good = header >= 24 && header <= 32 && wlan_header_length(data) == header &&
                       (data[1] & WLAN_FC1_PROTECTED);
    bool args_good = header_good && key_id <= 3 && number >= 1 && number <= CCMP_PN_MAX &&
                     body <= CCMP_PLAIN_MAX;
    if (!args_good) {
        CHECK(n == -EINVAL);
        return 0;
    }
    if (out_capacity < body + 16) {
        CHECK(n == -ENOSPC);
        return 0;
    }
    CHECK(n == (int)(body + 16));
    CHECK(((sealed[3] >> 6) & 3) == key_id && (sealed[3] & 0x20));
    CHECK(ccmp_header_pn(sealed) == number);
    CHECK(ccmp_decrypt(tk, data, header, sealed, body + 16, back, sizeof back, &pn));
    CHECK(pn == number);
    CHECK(memcmp(back, data + header, body) == 0);
    /* Any one bit changed in what CCMP protects is refused. */
    if (body > 0) {
        sealed[8 + size % body] ^= (uint8_t)(1u << (size & 7));
        CHECK(!ccmp_decrypt(tk, data, header, sealed, body + 16, back, sizeof back, &pn));
        CHECK(all_zero(back, sizeof back));
    }
    return 0;
}
