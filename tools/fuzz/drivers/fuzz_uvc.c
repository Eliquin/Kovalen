/*
 * fuzz_uvc.c - fuzz what a USB camera says: its configuration descriptor
 * and its payloads (drivers/usb/uvc_parse.c).
 *
 * Input: byte 0 chooses. Even: the rest is a configuration descriptor;
 * checked: the parse never reads outside it (AddressSanitizer: the copy
 * is exactly its size), every count stays inside its table, every kept
 * size and speed is one the parser promised (width and height not 0,
 * intervals not 0, a continuous range in order), the probe round-trips.
 * Odd: byte 1 sets the slot (its size and whether JPEG), then (length,
 * bytes) payloads, with a length of 255 meaning "a packet was lost";
 * checked: every piece the assembler hands over lands inside the slot (a
 * real buffer of exactly that size, so ASan sees a write past it), a
 * picture's size is never more than the slot, and an uncompressed one is
 * good only at exactly its size.
 */
#include <stdlib.h>
#include <string.h>
#include "drivers/usb/uvc_parse.h"

static void check_config(const uint8_t *data, size_t size)
{
    uint8_t *c = malloc(size ? size : 1);
    if (c == NULL)
        return;
    memcpy(c, data, size);
    static struct uvc_function f;
    (void)uvc_has_video(c, size);
    int r = uvc_parse_config(c, size, &f);
    if (r == 0) {
        if (f.stream_count > UVC_STREAMS_MAX || f.unit_count > UVC_UNITS_MAX)
            abort();
        for (uint8_t s = 0; s < f.stream_count; s++) {
            const struct uvc_stream *st = &f.streams[s];
            if (st->format_count > UVC_FORMATS_MAX || st->alt_count > UVC_ALTS_MAX)
                abort();
            for (uint8_t a = 0; a < st->alt_count; a++)
                (void)uvc_alt_bytes(&st->alts[a], (uint8_t)(1 + a % 4));
            for (uint8_t k = 0; k < st->format_count; k++) {
                const struct uvc_format *fmt = &st->formats[k];
                char name[8];
                uvc_format_name(fmt, name);
                if (memchr(name, 0, sizeof name) == NULL)
                    abort();
                if (fmt->frame_count > UVC_FRAMES_MAX)
                    abort();
                for (uint8_t i = 0; i < fmt->frame_count; i++) {
                    const struct uvc_frame *fr = &fmt->frames[i];
                    if (fr->width == 0 || fr->height == 0 || fr->index == 0)
                        abort();
                    if (fr->continuous) {
                        if (fr->intervals[0] == 0 || fr->intervals[0] > fr->intervals[1])
                            abort();
                    } else {
                        if (fr->interval_count == 0 || fr->interval_count > UVC_INTERVALS_MAX)
                            abort();
                        for (uint8_t v = 0; v < fr->interval_count; v++)
                            if (fr->intervals[v] == 0)
                                abort();
                    }
                }
            }
        }
    }
    if (size >= 26) {
        struct uvc_probe p, q;
        uvc_probe_read(c, size < UVC_PROBE_MAX ? size : UVC_PROBE_MAX, &p);
        uint8_t back[UVC_PROBE_MAX];
        uvc_probe_write(&p, back, 34);
        uvc_probe_read(back, 34, &q);
        if (q.format_index != p.format_index || q.interval != p.interval ||
            q.max_payload_bytes != p.max_payload_bytes)
            abort();
    }
    free(c);
}

static void check_payloads(const uint8_t *data, size_t size)
{
    if (size < 2)
        return;
    uint32_t max = 64u + (uint32_t)(data[1] & 0x7F) * 16u;
    bool jpeg = (data[1] & 0x80) != 0;
    uint32_t expect = jpeg ? 0 : max - (data[1] & 7) * 8u;
    uint8_t *slot = malloc(max);
    if (slot == NULL)
        return;
    struct uvc_assembler a;
    uvc_asm_init(&a, max, expect, jpeg);
    size_t i = 2;
    while (i < size) {
        uint8_t n = data[i++];
        if (n == 255) {
            uvc_asm_lost(&a);
            continue;
        }
        if (n > size - i)
            n = (uint8_t)(size - i);
        uint8_t *payload = malloc(n ? n : 1);           /* exact: ASan sees overreads */
        if (payload == NULL)
            break;
        memcpy(payload, data + i, n);
        i += n;
        struct uvc_feed f;
        uvc_asm_feed(&a, payload, n, &f);
        if (f.end_before && (f.before_bytes > max ||
                             (f.before_good && expect != 0 && f.before_bytes != expect)))
            abort();
        if (f.length != 0) {
            if ((uint64_t)f.offset + f.length > max)
                abort();
            if (f.data < payload || f.data + f.length > payload + n)
                abort();
            memcpy(slot + f.offset, f.data, f.length);
        }
        if (f.end_after && (f.after_bytes > max ||
                            (f.after_good && expect != 0 && f.after_bytes != expect)))
            abort();
        if (f.end_after && f.after_good && jpeg && (slot[0] != 0xFF || slot[1] != 0xD8))
            abort();
        free(payload);
    }
    free(slot);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    if ((data[0] & 1) == 0)
        check_config(data + 1, size - 1);
    else
        check_payloads(data, size);
    return 0;
}
