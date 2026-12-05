/*
 * fuzz_wifi.c - beacons and probe responses: what every access point in
 * radio range, real or not, gets to send us during a scan
 * (tools/fuzz/net).
 *
 * Input: one byte for the channel the radio is on and one for the
 * signal, then the whole 802.11 management frame. It goes through
 * wifi_parse_bss (the header, the fixed fields, every information
 * element: SSID, rates, DS, RSN, HT ...), then wifi_unsupported_reason,
 * which decides from the parsed RSN element whether we would join.
 * The results must stay inside their arrays (the SSID and RSN element
 * lengths), and the element finder must never point outside the frame.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "fuzz_net.h"
#include "net/wifi/wifi.h"

const char *fuzz_target_name = "wifi";

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "wifi: broken promise: %s\n", #c); abort(); } } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2)
        return 0;
    unsigned channel = data[0];
    int signal = -(int)data[1];
    data += 2;
    size -= 2;
    /* A copy exactly as long as the frame, so ASan sees any overrun. */
    uint8_t *frame = malloc(size ? size : 1);
    if (frame == NULL)
        abort();
    memcpy(frame, data, size);
    struct wifi_bss bss;
    memset(&bss, 0xA5, sizeof bss);
    if (wifi_parse_bss(frame, size, signal, channel, &bss)) {
        CHECK(bss.ssid_len <= NET_WIFI_SSID_MAX);
        CHECK(bss.rsn_ie_len <= WIFI_RSN_IE_MAX);
        CHECK(bss.rate_count <= WIFI_RATES_MAX);
        const char *why = wifi_unsupported_reason(&bss);
        CHECK(why == NULL || strlen(why) < 200);
    }
    /* The element list after the fixed fields (24 + 12 bytes). */
    if (size > 36) {
        for (unsigned id = 0; id < 256; id += 7) {
            const uint8_t *e = wifi_find_ie(frame + 36, size - 36, (uint8_t)id);
            if (e)
                CHECK(e >= frame + 36 && e + 2 <= frame + size && e + 2 + e[1] <= frame + size);
        }
    }
    free(frame);
    return 0;
}
