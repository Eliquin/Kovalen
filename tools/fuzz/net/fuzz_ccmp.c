/*
 * fuzz_ccmp.c - CCMP, the encryption of Wi-Fi data frames, which stays in
 * the kernel (src/net/wifi/wpa_crypto.c) (tools/fuzz/net).
 *
 * The first byte picks the 802.11 header's length (24-32 bytes); the rest
 * is a protected data frame: that header, the CCMP header, ciphertext and
 * MIC, for ccmp_decrypt. Anything not made with the key must be refused,
 * not overrun. Then the round trip: the same bytes, encrypted by us,
 * must decrypt to what went in, with the packet number we gave.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "net/wifi/wpa_crypto.h"

const char *fuzz_target_name = "ccmp";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "ccmp: broken promise: %s\n", #c); abort(); } } while (0)

static const uint8_t tk[16] = "tk--for-fuzzing";

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    size_t header = 24 + data[0] % 9;
    data++;
    size--;
    if (size < header)
        return 0;
    uint8_t plain[2400];
    uint64_t pn = 0;
    if (size - header <= sizeof plain + 16)
        ccmp_decrypt(tk, data, header, data + header, size - header, plain, &pn);
    size_t body = size - header;
    if (body > 1500)
        body = 1500;
    uint8_t sealed[1500 + 16], back[1500];
    ccmp_encrypt(tk, 77, 0, data, header, data + header, body, sealed);
    CHECK(ccmp_decrypt(tk, data, header, sealed, body + 16, back, &pn));
    CHECK(pn == 77);
    CHECK(memcmp(back, data + header, body) == 0);
    return 0;
}
