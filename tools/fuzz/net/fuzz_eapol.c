/*
 * fuzz_eapol.c - the WPA2 handshake's frames, from an access point (or
 * someone pretending to be one) (tools/fuzz/net).
 *
 * The first byte picks a mode:
 *
 *   0  raw: the rest is an EAPOL frame as received. It goes through what
 *      wifi.c's handle_eapol does with it: the 512-byte limit,
 *      eapol_parse_key, eapol_check_mic with a key, aes_key_unwrap of the
 *      key data, eapol_parse_key_data of the result.
 *   1  well made: the rest is the PLAIN key data (elements, KDEs) of a
 *      message 3. The harness wraps it with the KEK and builds the frame
 *      with the right MIC, as a real AP that knows the password would.
 *      So the MIC and the unwrap must succeed - those are checked - and
 *      the fuzzer's bytes reach eapol_parse_key_data, the parser an
 *      attacker who knows the password (any guest on the network) can
 *      feed.
 *   2  CCMP: the rest is a protected data frame (an 802.11 header of
 *      24-32 bytes chosen by the next byte, then the CCMP header,
 *      ciphertext and MIC) for ccmp_decrypt. A frame we encrypted
 *      ourselves must decrypt to what went in; anything else must be
 *      refused, not overrun.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "net/wifi/eapol.h"
#include "net/wifi/wpa_crypto.h"
#include "lib/aes.h"

const char *fuzz_target_name = "eapol";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "eapol: broken promise: %s\n", #c); abort(); } } while (0)

static const uint8_t kck[16] = "kck-for-fuzzing";
static const uint8_t kek[16] = "kek-for-fuzzing";
static const uint8_t tk[16]  = "tk--for-fuzzing";

/* What wifi.c does with a message 3 or a group key message. */
static void handle(uint8_t *frame, size_t length, bool must_be_good)
{
    if (length > EAPOL_FRAME_MAX)
        return;
    struct eapol_key k;
    if (!eapol_parse_key(frame, length, &k)) {
        CHECK(!must_be_good);
        return;
    }
    CHECK(k.data + k.data_length <= frame + length);
    bool mic_ok = eapol_check_mic(frame, length, kck);
    CHECK(mic_ok || !must_be_good);
    if (k.data_length < 24 || k.data_length % 8 != 0) {
        CHECK(!must_be_good);
        return;
    }
    uint8_t data[EAPOL_FRAME_MAX];
    bool unwrapped = aes_key_unwrap(kek, k.data, k.data_length, data);
    CHECK(unwrapped || !must_be_good);
    /* Unwrapped or not (zeros then), parse what is there: the parser
     * must never trust its input either way. */
    uint8_t gtk[WPA_GTK_MAX];
    size_t gtk_len = 0;
    unsigned gtk_id = 0;
    const uint8_t *rsn = NULL;
    if (eapol_parse_key_data(data, k.data_length - 8, gtk, &gtk_len, &gtk_id, &rsn)) {
        CHECK(gtk_len <= WPA_GTK_MAX);
        if (rsn)
            CHECK(rsn >= data && rsn + 2 + rsn[1] <= data + k.data_length - 8);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    uint8_t mode = data[0] % 3;
    data++;
    size--;
    if (mode == 0) {
        uint8_t frame[EAPOL_FRAME_MAX];
        if (size > sizeof frame)
            return 0;
        memcpy(frame, data, size);
        handle(frame, size, false);
    } else if (mode == 1) {
        /* Key data is padded to a multiple of 8, at least 16 (12.7.2). */
        uint8_t plain[EAPOL_FRAME_MAX], wrapped[EAPOL_FRAME_MAX];
        size_t n = size;
        if (n > EAPOL_FRAME_MAX - EAPOL_HEADER - EAPOL_KEY_BODY - 8 - 8)
            n = EAPOL_FRAME_MAX - EAPOL_HEADER - EAPOL_KEY_BODY - 8 - 8;
        memcpy(plain, data, n);
        bool first = true;              /* padding is DD 00 00 ... */
        while (n < 16 || n % 8 != 0) {
            plain[n++] = first ? 0xDD : 0;
            first = false;
        }
        aes_key_wrap(kek, plain, n, wrapped);
        uint8_t frame[EAPOL_FRAME_MAX], nonce[32] = { 1 };
        size_t length = eapol_build_key(frame, 0x13CA, 16, 2, nonce, wrapped, n + 8, kck);
        if (length == 0)
            return 0;
        handle(frame, length, true);
    } else {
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
        /* And the round trip: what we encrypt comes back. */
        size_t body = size - header;
        if (body > 1500)
            body = 1500;
        uint8_t sealed[1500 + 16], back[1500];
        ccmp_encrypt(tk, 77, 0, data, header, data + header, body, sealed);
        CHECK(ccmp_decrypt(tk, data, header, sealed, body + 16, back, &pn));
        CHECK(pn == 77);
        CHECK(memcmp(back, data + header, body) == 0);
    }
    return 0;
}
