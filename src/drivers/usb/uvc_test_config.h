/*
 * uvc_test_config.h - a camera's configuration descriptor, made up for
 * the tests (uvc_parse_test.c, xhci_test.c): what a laptop's built-in
 * high-speed webcam typically says (UVC 1.1). A VideoControl interface
 * with a camera terminal (privacy shutter reported: bit 18), a
 * processing unit and a streaming output; one VideoStreaming interface
 * with YUY2 at 640x480 (30, 15 fps), 1280x720 (10 fps) and 320x240 (30
 * fps), Motion JPEG at 1280x720 and 640x480 (30 fps), and three
 * isochronous settings: 128, 1024 and 3 x 1020 bytes a microframe.
 * Every length here is right; the tests break them on purpose.
 */
#ifndef DRIVERS_USB_UVC_TEST_CONFIG_H
#define DRIVERS_USB_UVC_TEST_CONFIG_H

#include <stdint.h>
#include <stddef.h>
#include "lib/string.h"

struct tcfg {
    uint8_t *b;
    size_t   n, cap;
};

static inline void tcfg_put(struct tcfg *t, const uint8_t *bytes, size_t n)
{
    if (t->n + n <= t->cap)
        memcpy(t->b + t->n, bytes, n);
    t->n += n;
}

#define TCFG(t, ...) do {                                                    \
        const uint8_t tcfg_bytes_[] = { __VA_ARGS__ };                       \
        tcfg_put((t), tcfg_bytes_, sizeof tcfg_bytes_);                      \
    } while (0)
#define LE16(v) (uint8_t)(v), (uint8_t)((v) >> 8)
#define LE32(v) (uint8_t)(v), (uint8_t)((v) >> 8), (uint8_t)((v) >> 16), (uint8_t)((v) >> 24)

static inline void tcfg_frame(struct tcfg *t, uint8_t subtype, uint8_t index, uint16_t w,
                              uint16_t h, uint32_t max_bytes, uint32_t i1, uint32_t i2)
{
    uint8_t count = i2 ? 2 : 1;
    TCFG(t, (uint8_t)(26 + 4 * count), 0x24, subtype, index, 0, LE16(w), LE16(h),
         LE32(w * h * 16u * 10), LE32(w * h * 16u * 30), LE32(max_bytes), LE32(i1), count,
         LE32(i1));
    if (i2)
        TCFG(t, LE32(i2));
}

static inline void tcfg_iso_alt(struct tcfg *t, uint8_t alt, uint16_t max_packet)
{
    TCFG(t, 9, 4, 1, alt, 1, 0x0E, 2, 0, 0);
    TCFG(t, 7, 5, 0x81, 0x05, LE16(max_packet), 1);
}

/* Fills `out` (at least 512 bytes); returns the length. */
static inline size_t tcfg_build(uint8_t *out, size_t cap)
{
    struct tcfg t = { out, 0, cap };
    TCFG(&t, 9, 2, 0, 0, 2, 1, 0, 0x80, 250);       /* configuration: total later */
    TCFG(&t, 8, 0x0B, 0, 2, 0x0E, 3, 0, 0);         /* interface association */
    TCFG(&t, 9, 4, 0, 0, 1, 0x0E, 1, 0, 0);         /* VideoControl */
    TCFG(&t, 13, 0x24, 1, LE16(0x0110), LE16(13 + 18 + 11 + 9), LE32(48000000), 1, 1);
    TCFG(&t, 18, 0x24, 2, 1, LE16(0x0201), 0, 0, LE16(0), LE16(0), LE16(0), 3,
         0x0E, 0x00, 0x04);                         /* camera terminal: privacy (D18) */
    TCFG(&t, 11, 0x24, 5, 2, 1, LE16(0), 2, 0x7F, 0x15, 0);    /* processing unit */
    TCFG(&t, 9, 0x24, 3, 3, LE16(0x0101), 0, 2, 0); /* output terminal: streaming */
    TCFG(&t, 7, 5, 0x83, 3, LE16(16), 6);           /* status interrupt endpoint */
    TCFG(&t, 9, 4, 1, 0, 0, 0x0E, 2, 0, 0);         /* VideoStreaming, setting 0 */
    size_t header_at = t.n;
    TCFG(&t, 15, 0x24, 1, 2, LE16(0), 0x81, 0, 3, 0, 0, 0, 1, 0, 0);
    /* YUY2 */
    TCFG(&t, 27, 0x24, 4, 1, 3, 'Y', 'U', 'Y', '2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
         0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71, 16, 1, 0, 0, 0, 0);
    tcfg_frame(&t, 5, 1, 640, 480, 614400, 333333, 666666);
    tcfg_frame(&t, 5, 2, 1280, 720, 1843200, 1000000, 0);
    tcfg_frame(&t, 5, 3, 320, 240, 153600, 333333, 0);
    /* MJPEG */
    TCFG(&t, 11, 0x24, 6, 2, 2, 1, 1, 0, 0, 0, 0);
    tcfg_frame(&t, 7, 1, 1280, 720, 1843200, 333333, 0);
    tcfg_frame(&t, 7, 2, 640, 480, 614400, 333333, 0);
    TCFG(&t, 6, 0x24, 0x0D, 1, 1, 4);               /* colour matching */
    size_t vs_length = t.n - header_at;
    tcfg_iso_alt(&t, 1, 128);
    tcfg_iso_alt(&t, 2, 1024);
    tcfg_iso_alt(&t, 3, 0x13FC);                    /* 3 x 1020 */
    if (t.n <= cap) {
        out[2] = (uint8_t)t.n;
        out[3] = (uint8_t)(t.n >> 8);
        out[header_at + 4] = (uint8_t)vs_length;
        out[header_at + 5] = (uint8_t)(vs_length >> 8);
    }
    return t.n;
}

#endif
