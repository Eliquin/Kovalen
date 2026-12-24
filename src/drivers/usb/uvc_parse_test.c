/*
 * uvc_parse_test.c - the USB Video Class parser and payload assembler
 * (uvc_parse.c) on a made-up laptop webcam (uvc_test_config.h), and on
 * the lies a hostile or broken camera could tell. The fuzzer
 * (tools/fuzz/drivers, target uvc) throws random bytes at the same code.
 */
#include "test/ktest.h"
#include "drivers/usb/uvc_parse.h"
#include "drivers/usb/uvc_test_config.h"
#include "mm/kheap.h"
#include "lib/string.h"
#include "lib/errno.h"

static uint8_t cfg[1024];

KTEST(uvc_reads_a_webcams_descriptors)
{
    size_t n = tcfg_build(cfg, sizeof cfg);
    KCHECK(n > 0 && n <= sizeof cfg);
    KCHECK(uvc_has_video(cfg, n));
    struct uvc_function *f = kzalloc(sizeof *f);
    KCHECK(f != NULL);
    KCHECK_EQ(uvc_parse_config(cfg, n, f), 0);
    KCHECK_EQ(f->problems, 0u);
    KCHECK_EQ(f->bcd_uvc, 0x0110);
    KCHECK_EQ(f->vc_interface, 0);
    KCHECK_EQ(f->camera_terminal, 1);
    KCHECK(f->camera_controls & UVC_CT_PRIVACY_BIT);
    KCHECK_EQ(f->status_endpoint, 0x83);
    KCHECK_EQ(f->unit_count, 3);
    KCHECK_EQ(f->stream_count, 1);
    const struct uvc_stream *s = &f->streams[0];
    KCHECK_EQ(s->interface, 1);
    KCHECK_EQ(s->header_endpoint, 0x81);
    KCHECK(!s->bulk);
    KCHECK_EQ(s->format_count, 2);
    KCHECK_EQ(s->formats[0].kind, UVC_KIND_YUY2);
    KCHECK_EQ(s->formats[0].frame_count, 3);
    KCHECK_EQ(s->formats[0].frames[0].width, 640);
    KCHECK_EQ(s->formats[0].frames[0].interval_count, 2);
    KCHECK_EQ(s->formats[0].frames[0].intervals[1], 666666u);
    KCHECK_EQ(s->formats[1].kind, UVC_KIND_MJPEG);
    KCHECK_EQ(s->formats[1].frames[0].height, 720);
    KCHECK_EQ(s->alt_count, 4);                     /* settings 0..3 */
    KCHECK_EQ(s->alts[0].ep_address, 0);
    KCHECK_EQ(uvc_alt_bytes(&s->alts[1], 3), 128u);
    KCHECK_EQ(uvc_alt_bytes(&s->alts[3], 3), 3060u);
    KCHECK_EQ(uvc_alt_bytes(&s->alts[3], 1), 1020u);    /* full speed: one */
    char name[8];
    uvc_format_name(&s->formats[0], name);
    KCHECK_STR_EQ(name, "YUY2");
    kfree(f);
}

KTEST(uvc_survives_lying_descriptors)
{
    struct uvc_function *f = kzalloc(sizeof *f);
    KCHECK(f != NULL);
    size_t n = tcfg_build(cfg, sizeof cfg);
    /* Cut anywhere: never read past the end; what came first is kept. */
    for (size_t cut = 0; cut < n; cut += 7) {
        int r = uvc_parse_config(cfg, cut, f);
        KCHECK(r == 0 || r == -ENOENT || r == -EINVAL);
        KCHECK(f->stream_count <= UVC_STREAMS_MAX);
    }
    /* A descriptor whose length runs past the end: noted, kept so far. */
    uint8_t *bad = kmalloc(n);
    KCHECK(bad != NULL);
    memcpy(bad, cfg, n);
    bad[n - 7] = 200;                               /* the last endpoint's length */
    KCHECK_EQ(uvc_parse_config(bad, n, f), 0);
    KCHECK(f->problems & UVC_PROBLEM_TRUNCATED);
    /* A zero length would loop forever if believed. */
    memcpy(bad, cfg, n);
    bad[9 + 8] = 0;                                 /* the VideoControl interface */
    KCHECK(uvc_parse_config(bad, n, f) != 0 || (f->problems & UVC_PROBLEM_TRUNCATED));
    /* A frame descriptor saying 255 intervals in 30 bytes: capped, noted. */
    memcpy(bad, cfg, n);
    /* (the first 640x480 frame: 34 bytes, two intervals; a VideoControl
     * processing unit also has subtype 5, so the length tells them apart) */
    for (size_t i = 0; i + 26 < n; i += bad[i] ? bad[i] : 1)
        if (bad[i] == 34 && bad[i + 1] == 0x24 && bad[i + 2] == 5) {
            bad[i + 25] = 255;
            break;
        }
    KCHECK_EQ(uvc_parse_config(bad, n, f), 0);
    KCHECK(f->problems & UVC_PROBLEM_BAD_FRAME);
    KCHECK(f->streams[0].formats[0].frames[0].interval_count <= UVC_INTERVALS_MAX);
    /* YUY2 claiming 24 bits a pixel is not YUY2. */
    memcpy(bad, cfg, n);
    for (size_t i = 0; i + 27 < n; i += bad[i] ? bad[i] : 1)
        if (bad[i + 1] == 0x24 && bad[i + 2] == 4) {
            bad[i + 21] = 24;
            break;
        }
    KCHECK_EQ(uvc_parse_config(bad, n, f), 0);
    KCHECK_EQ(f->streams[0].formats[0].kind, UVC_KIND_OTHER);
    /* No video function at all. */
    static const uint8_t disk[] = { 9, 2, 32, 0, 1, 1, 0, 0x80, 50,
                                    9, 4, 0, 0, 2, 8, 6, 0x50, 0 };
    KCHECK_EQ(uvc_parse_config(disk, sizeof disk, f), -ENOENT);
    KCHECK(!uvc_has_video(disk, sizeof disk));
    kfree(bad);
    kfree(f);
}

KTEST(uvc_probe_round_trips_in_each_version)
{
    struct uvc_probe p = { .hint = 1, .format_index = 2, .frame_index = 3, .interval = 333333,
                           .max_frame_bytes = 614400, .max_payload_bytes = 3060,
                           .clock_hz = 48000000 };
    uint8_t buf[UVC_PROBE_MAX];
    KCHECK_EQ(uvc_probe_length(0x0100), 26u);
    KCHECK_EQ(uvc_probe_length(0x0110), 34u);
    KCHECK_EQ(uvc_probe_length(0x0150), 48u);
    struct uvc_probe back;
    uvc_probe_write(&p, buf, 34);
    uvc_probe_read(buf, 34, &back);
    KCHECK_EQ(back.format_index, 2);
    KCHECK_EQ(back.frame_index, 3);
    KCHECK_EQ(back.interval, 333333u);
    KCHECK_EQ(back.max_payload_bytes, 3060u);
    KCHECK_EQ(back.clock_hz, 48000000u);
    uvc_probe_write(&p, buf, 26);
    uvc_probe_read(buf, 26, &back);
    KCHECK_EQ(back.clock_hz, 0u);                   /* UVC 1.0 has none */
    uvc_probe_read(buf, 10, &back);                 /* too short: all zero */
    KCHECK_EQ(back.format_index, 0);
}

/* A payload: header (2 bytes, or 12 with PTS and SCR) and data. */
static uint32_t payload(uint8_t *out, uint8_t flags, const uint8_t *data, uint32_t n, bool times)
{
    uint32_t h = times ? 12 : 2;
    out[0] = (uint8_t)h;
    out[1] = (uint8_t)(flags | UVC_HEADER_EOH | (times ? UVC_HEADER_PTS | UVC_HEADER_SCR : 0));
    memset(out + 2, 0x55, h - 2);
    memcpy(out + h, data, n);
    return h + n;
}

KTEST(uvc_assembles_pictures_and_drops_damaged_ones)
{
    struct uvc_assembler a;
    struct uvc_feed f;
    uint8_t p[64], data[32];
    for (int i = 0; i < 32; i++)
        data[i] = (uint8_t)i;
    /* Uncompressed, 40 bytes a picture: 20 + 20, EOF on the second. */
    uvc_asm_init(&a, 64, 40, false);
    uvc_asm_feed(&a, p, payload(p, 0, data, 20, true), &f);
    KCHECK(!f.end_before && !f.end_after && f.length == 20 && f.offset == 0);
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_EOF, data, 20, false), &f);
    KCHECK(f.length == 20 && f.offset == 20 && f.end_after && f.after_good);
    KCHECK_EQ(f.after_bytes, 40u);
    /* An empty payload between pictures means nothing. */
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_FID, data, 0, false), &f);
    KCHECK(!f.end_before && !f.end_after && f.length == 0);
    /* No EOF: the FID flip ends it. */
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_FID, data, 20, false), &f);
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_FID, data, 20, false), &f);
    uvc_asm_feed(&a, p, payload(p, 0, data, 20, false), &f);
    KCHECK(f.end_before && f.before_good && f.before_bytes == 40);
    KCHECK(f.length == 20 && f.offset == 0);        /* the new one began */
    /* Wrong size: not good. */
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_EOF, data, 10, false), &f);
    KCHECK(f.end_after && !f.after_good);
    /* The camera's error bit damages the picture. */
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_FID | UVC_HEADER_ERR, data, 20, false), &f);
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_FID | UVC_HEADER_EOF, data, 20, false), &f);
    KCHECK(f.end_after && !f.after_good);
    /* A lost packet damages the picture it fell in... */
    uvc_asm_feed(&a, p, payload(p, 0, data, 20, false), &f);
    uvc_asm_lost(&a);
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_EOF, data, 20, false), &f);
    KCHECK(f.end_after && !f.after_good);
    /* ...or, lost between pictures, the next one. */
    uvc_asm_lost(&a);
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_FID, data, 20, false), &f);
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_FID | UVC_HEADER_EOF, data, 20, false), &f);
    KCHECK(f.end_after && !f.after_good);
    /* More than fits: dropped, never written past the slot. */
    uvc_asm_init(&a, 30, 0, false);
    uvc_asm_feed(&a, p, payload(p, 0, data, 20, false), &f);
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_EOF, data, 20, false), &f);
    KCHECK(f.length == 0 && f.end_after && !f.after_good);
    KCHECK_EQ(a.overflows, 1u);
    /* Headers that lie: longer than the payload, shorter than its time
     * stamps, a payload of one byte. */
    p[0] = 50;
    p[1] = 0;
    uvc_asm_feed(&a, p, 10, &f);
    KCHECK_EQ(f.length, 0u);
    p[0] = 4;
    p[1] = UVC_HEADER_PTS | UVC_HEADER_SCR;
    uvc_asm_feed(&a, p, 20, &f);
    KCHECK_EQ(f.length, 0u);
    uvc_asm_feed(&a, p, 1, &f);
    KCHECK_EQ(a.bad_headers, 3u);
    /* JPEG: must start with FF D8. */
    uvc_asm_init(&a, 64, 0, true);
    uint8_t jpeg[8] = { 0xFF, 0xD8, 1, 2, 3, 4, 0xFF, 0xD9 };
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_EOF, jpeg, 8, false), &f);
    KCHECK(f.end_after && f.after_good && f.after_bytes == 8);
    uvc_asm_feed(&a, p, payload(p, UVC_HEADER_FID | UVC_HEADER_EOF, data, 8, false), &f);
    KCHECK(f.end_after && !f.after_good);
}
