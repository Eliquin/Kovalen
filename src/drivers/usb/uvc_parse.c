/*
 * uvc_parse.c - a USB Video Class camera's descriptors and payloads, read
 * with every length checked (uvc_parse.h says what and why).
 *
 * THE DESCRIPTORS (UVC 1.5 section 3). A camera's configuration holds an
 * interface association: one VideoControl interface (class 0x0E,
 * subclass 1) and one or more VideoStreaming interfaces (subclass 2).
 * After each interface descriptor come class-specific descriptors
 * (CS_INTERFACE, 0x24), then its endpoints:
 *   VideoControl: a header (the UVC version, the clock, the streaming
 *     interfaces it owns), then terminals and units - the camera
 *     terminal's bmControls say which controls it has, bit 18 being the
 *     privacy shutter.
 *   VideoStreaming, alternate setting 0: an input header (how many
 *     formats, the endpoint), then each format (uncompressed with a GUID
 *     naming YUY2 or NV12, Motion JPEG, frame based) followed by its
 *     frame descriptors: a size, the biggest picture, the speeds (frame
 *     intervals in 100 ns: a list, or a continuous min/max/step).
 *   VideoStreaming, settings 1..n: one isochronous endpoint each, of
 *     growing bandwidth (setting 0 has none, so an idle camera takes no
 *     bus time). A bulk camera has its bulk endpoint in setting 0.
 * Everything is the device's word: a length that runs past the end stops
 * the walk (what was read so far is kept), a descriptor shorter than its
 * kind needs is skipped, counts are capped at what we keep, and the
 * problems are noted for the report instead of trusted.
 *
 * THE PAYLOADS (UVC 1.5 section 2.4.3.3): every isochronous TD (one
 * service interval) or bulk transfer starts with a header - its length,
 * then bmHeaderInfo (FID, EOF, PTS, SCR, ERR, EOH), then the optional
 * time stamps - and the rest is picture data. Pictures are told apart by
 * FID, which flips at each new one; EOF marks the last payload (some
 * cameras never set it: then the flip ends the picture, as Linux's
 * uvc_video.c also allows). Empty payloads (a header alone) come between
 * pictures all the time and mean nothing.
 */
#include "drivers/usb/uvc_parse.h"
#include "lib/string.h"
#include "lib/errno.h"

#define CS_INTERFACE        0x24
#define CC_VIDEO            0x0E
#define SC_VIDEOCONTROL     1
#define SC_VIDEOSTREAMING   2

#define VC_HEADER           1
#define VC_INPUT_TERMINAL   2
#define VC_OUTPUT_TERMINAL  3
#define VC_SELECTOR_UNIT    4
#define VC_PROCESSING_UNIT  5
#define VC_EXTENSION_UNIT   6

#define VS_INPUT_HEADER         1
#define VS_FORMAT_UNCOMPRESSED  4
#define VS_FRAME_UNCOMPRESSED   5
#define VS_FORMAT_MJPEG         6
#define VS_FRAME_MJPEG          7
#define VS_FORMAT_FRAME_BASED   0x10
#define VS_FRAME_FRAME_BASED    0x11

#define ITT_CAMERA          0x0201

/* The GUIDs' common tail ({xxxxxxxx-0000-0010-8000-00AA00389B71}). */
static const uint8_t guid_tail[12] = {
    0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
};

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static enum uvc_kind kind_of_guid(const uint8_t guid[16])
{
    if (memcmp(guid + 4, guid_tail, sizeof guid_tail) != 0)
        return UVC_KIND_OTHER;
    if (memcmp(guid, "YUY2", 4) == 0)
        return UVC_KIND_YUY2;
    if (memcmp(guid, "NV12", 4) == 0)
        return UVC_KIND_NV12;
    return UVC_KIND_OTHER;
}

bool uvc_has_video(const uint8_t *c, size_t length)
{
    size_t i = 0;
    while (i + 2 <= length) {
        uint8_t len = c[i];
        if (len < 2 || len > length - i)
            return false;
        if (c[i + 1] == 4 && len >= 9 && c[i + 5] == CC_VIDEO && c[i + 6] == SC_VIDEOCONTROL)
            return true;
        i += len;
    }
    return false;
}

/* The streaming interface `number`, made if it is new and there is room. */
static struct uvc_stream *stream_for(struct uvc_function *f, uint8_t number, bool make)
{
    for (uint8_t s = 0; s < f->stream_count; s++)
        if (f->streams[s].interface == number)
            return &f->streams[s];
    if (!make)
        return NULL;
    if (f->stream_count >= UVC_STREAMS_MAX) {
        f->problems |= UVC_PROBLEM_TOO_MANY;
        return NULL;
    }
    struct uvc_stream *s = &f->streams[f->stream_count++];
    memset(s, 0, sizeof *s);
    s->interface = number;
    return s;
}

/* Is interface `number` one the control interface's header names? With
 * no header (or an empty list), every streaming interface after the
 * control interface counts. */
static bool owned(const uint8_t *list, uint8_t count, uint8_t number)
{
    if (count == 0)
        return true;
    for (uint8_t i = 0; i < count; i++)
        if (list[i] == number)
            return true;
    return false;
}

/* A frame descriptor (subtype 5, 7 or 0x11) of `len` bytes at d. */
static void read_frame(struct uvc_function *f, struct uvc_format *fmt, const uint8_t *d,
                       uint8_t len)
{
    bool frame_based = d[2] == VS_FRAME_FRAME_BASED;
    if (len < 26) {
        f->problems |= UVC_PROBLEM_BAD_FRAME;
        return;
    }
    if (fmt->frame_count >= UVC_FRAMES_MAX) {
        f->problems |= UVC_PROBLEM_TOO_MANY;
        return;
    }
    struct uvc_frame fr;
    memset(&fr, 0, sizeof fr);
    fr.index = d[3];
    fr.width = le16(d + 5);
    fr.height = le16(d + 7);
    uint8_t type;
    size_t at;
    if (frame_based) {
        fr.max_bytes = 0;
        fr.default_interval = le32(d + 17);
        type = d[21];
        at = 26;
    } else {
        fr.max_bytes = le32(d + 17);
        fr.default_interval = le32(d + 21);
        type = d[25];
        at = 26;
    }
    if (fr.index == 0 || fr.width == 0 || fr.height == 0) {
        f->problems |= UVC_PROBLEM_BAD_FRAME;
        return;
    }
    if (type == 0) {
        if (len < at + 12) {
            f->problems |= UVC_PROBLEM_BAD_FRAME;
            return;
        }
        fr.continuous = true;
        fr.intervals[0] = le32(d + at);
        fr.intervals[1] = le32(d + at + 4);
        fr.intervals[2] = le32(d + at + 8);
        if (fr.intervals[0] == 0 || fr.intervals[0] > fr.intervals[1]) {
            f->problems |= UVC_PROBLEM_BAD_FRAME;
            return;
        }
    } else {
        /* A list: as many as fit in the descriptor and in our table;
         * an interval of 0 (an infinite speed) is a lie and left out. */
        if (len < at + 4u * type)
            f->problems |= UVC_PROBLEM_BAD_FRAME;
        for (uint8_t k = 0; k < type && at + 4u * k + 4 <= len; k++) {
            uint32_t v = le32(d + at + 4u * k);
            if (v == 0) {
                f->problems |= UVC_PROBLEM_BAD_FRAME;
                continue;
            }
            if (fr.interval_count >= UVC_INTERVALS_MAX) {
                f->problems |= UVC_PROBLEM_TOO_MANY;
                break;
            }
            fr.intervals[fr.interval_count++] = v;
        }
        if (fr.interval_count == 0) {
            f->problems |= UVC_PROBLEM_BAD_FRAME;
            return;
        }
    }
    if (fr.default_interval == 0)
        fr.default_interval = fr.continuous ? fr.intervals[0] : fr.intervals[0];
    fmt->frames[fmt->frame_count++] = fr;
}

/* A class-specific descriptor of a streaming interface (setting 0). */
static void read_vs(struct uvc_function *f, struct uvc_stream *s, struct uvc_format **current,
                    const uint8_t *d, uint8_t len)
{
    uint8_t subtype = d[2];
    switch (subtype) {
    case VS_INPUT_HEADER:
        if (len >= 13) {
            s->formats_declared = d[3];
            s->header_endpoint = d[6];
            s->terminal_link = d[8];
        }
        return;
    case VS_FORMAT_UNCOMPRESSED:
    case VS_FORMAT_MJPEG:
    case VS_FORMAT_FRAME_BASED: {
        *current = NULL;
        size_t need = subtype == VS_FORMAT_MJPEG ? 11 : subtype == VS_FORMAT_UNCOMPRESSED ? 27 : 28;
        if (len < need) {
            f->problems |= UVC_PROBLEM_BAD_FRAME;
            return;
        }
        if (s->format_count >= UVC_FORMATS_MAX) {
            f->problems |= UVC_PROBLEM_TOO_MANY;
            return;
        }
        struct uvc_format *fmt = &s->formats[s->format_count++];
        memset(fmt, 0, sizeof *fmt);
        fmt->index = d[3];
        fmt->frames_declared = d[4];
        fmt->subtype = subtype;
        if (subtype == VS_FORMAT_MJPEG) {
            fmt->kind = UVC_KIND_MJPEG;
            fmt->default_frame = d[6];
        } else {
            memcpy(fmt->guid, d + 5, 16);
            fmt->bits_per_pixel = d[21];
            fmt->default_frame = d[22];
            fmt->kind = subtype == VS_FORMAT_UNCOMPRESSED ? kind_of_guid(fmt->guid)
                                                          : UVC_KIND_OTHER;
            /* YUY2 is 16 bits a pixel, NV12 12: a format that says
             * otherwise is not what its name claims. */
            if ((fmt->kind == UVC_KIND_YUY2 && fmt->bits_per_pixel != 16) ||
                (fmt->kind == UVC_KIND_NV12 && fmt->bits_per_pixel != 12)) {
                fmt->kind = UVC_KIND_OTHER;
                f->problems |= UVC_PROBLEM_BAD_FRAME;
            }
        }
        *current = fmt;
        return;
    }
    case VS_FRAME_UNCOMPRESSED:
    case VS_FRAME_MJPEG:
    case VS_FRAME_FRAME_BASED: {
        struct uvc_format *fmt = *current;
        uint8_t want = subtype == VS_FRAME_UNCOMPRESSED ? VS_FORMAT_UNCOMPRESSED
                     : subtype == VS_FRAME_MJPEG ? VS_FORMAT_MJPEG : VS_FORMAT_FRAME_BASED;
        if (fmt == NULL || fmt->subtype != want) {
            f->problems |= UVC_PROBLEM_ORPHAN;
            return;
        }
        read_frame(f, fmt, d, len);
        return;
    }
    default:
        return;                 /* still images, colour matching: not needed */
    }
}

/* A class-specific descriptor of the control interface. */
static void read_vc(struct uvc_function *f, const uint8_t *d, uint8_t len, uint8_t *owned_list,
                    uint8_t *owned_count)
{
    uint8_t subtype = d[2];
    if (subtype == VC_HEADER) {
        if (len < 12)
            return;
        f->bcd_uvc = le16(d + 3);
        f->clock_hz = le32(d + 7);
        uint8_t n = d[11];
        for (uint8_t k = 0; k < n && 12u + k < len && *owned_count < 16; k++)
            owned_list[(*owned_count)++] = d[12 + k];
        return;
    }
    if (subtype < VC_INPUT_TERMINAL || subtype > VC_EXTENSION_UNIT || len < 4)
        return;
    struct uvc_unit u;
    memset(&u, 0, sizeof u);
    u.subtype = subtype;
    u.id = d[3];
    if ((subtype == VC_INPUT_TERMINAL || subtype == VC_OUTPUT_TERMINAL) && len >= 6)
        u.terminal_type = le16(d + 4);
    if (subtype == VC_INPUT_TERMINAL && u.terminal_type == ITT_CAMERA && len >= 15) {
        uint8_t size = d[14];
        for (uint8_t k = 0; k < size && k < 4 && 15u + k < len; k++)
            u.controls |= (uint32_t)d[15 + k] << (8 * k);
        if (f->camera_terminal == 0) {
            f->camera_terminal = u.id;
            f->camera_controls = u.controls;
        }
    } else if (subtype == VC_PROCESSING_UNIT && len >= 8) {
        uint8_t size = d[7];
        for (uint8_t k = 0; k < size && k < 4 && 8u + k < len; k++)
            u.controls |= (uint32_t)d[8 + k] << (8 * k);
    }
    if (f->unit_count < UVC_UNITS_MAX)
        f->units[f->unit_count++] = u;
    else
        f->problems |= UVC_PROBLEM_TOO_MANY;
}

int uvc_parse_config(const uint8_t *c, size_t length, struct uvc_function *f)
{
    memset(f, 0, sizeof *f);
    if (length < 9 || c[1] != 2)
        return -EINVAL;
    bool have_vc = false, in_vc = false;
    uint8_t owned_list[16], owned_count = 0;
    struct uvc_stream *stream = NULL;           /* the current streaming interface */
    struct uvc_alt *alt = NULL;                 /* ... and its current setting     */
    struct uvc_format *format = NULL;
    uint8_t alt_number = 0;
    bool last_endpoint_ours = false;            /* the companion goes with it     */
    size_t i = 0;
    while (i + 2 <= length) {
        uint8_t len = c[i], type = c[i + 1];
        if (len < 2 || len > length - i) {
            f->problems |= UVC_PROBLEM_TRUNCATED;
            break;
        }
        const uint8_t *d = c + i;
        i += len;
        if (type == 4) {                        /* interface */
            last_endpoint_ours = false;
            in_vc = false;
            stream = NULL;
            alt = NULL;
            format = NULL;
            if (len < 9)
                continue;
            uint8_t number = d[2], setting = d[3], cls = d[5], sub = d[6];
            if (cls != CC_VIDEO)
                continue;
            if (sub == SC_VIDEOCONTROL) {
                if (have_vc) {
                    /* A second camera function in the same device (an
                     * infrared camera, say): its interfaces are not ours. */
                    have_vc = true;
                    owned_count = 0xFF;         /* nothing more is owned */
                    continue;
                }
                have_vc = true;
                in_vc = setting == 0;
                f->vc_interface = number;
                continue;
            }
            if (sub != SC_VIDEOSTREAMING || !have_vc || owned_count == 0xFF ||
                !owned(owned_list, owned_count, number))
                continue;
            stream = stream_for(f, number, true);
            if (stream == NULL)
                continue;
            alt_number = setting;
            if (stream->alt_count < UVC_ALTS_MAX) {
                alt = &stream->alts[stream->alt_count++];
                memset(alt, 0, sizeof *alt);
                alt->alt = setting;
            } else {
                f->problems |= UVC_PROBLEM_TOO_MANY;
            }
        } else if (type == CS_INTERFACE && len >= 3) {
            if (in_vc)
                read_vc(f, d, len, owned_list, &owned_count);
            else if (stream != NULL && alt_number == 0)
                read_vs(f, stream, &format, d, len);
        } else if (type == 5 && len >= 7) {     /* endpoint */
            last_endpoint_ours = false;
            uint8_t address = d[2], attributes = d[3];
            if (in_vc && (attributes & 3) == 3 && (address & 0x80)) {
                f->status_endpoint = address;
            } else if (alt != NULL && alt->ep_address == 0 && (address & 0x80) &&
                       ((attributes & 3) == 1 || (attributes & 3) == 2)) {
                alt->ep_address = address;
                alt->ep_attributes = attributes;
                alt->max_packet = le16(d + 4);
                alt->interval = d[6];
                if ((attributes & 3) == 2 && stream != NULL)
                    stream->bulk = true;
                last_endpoint_ours = true;
            }
        } else if (type == 0x30 && len >= 6 && last_endpoint_ours && alt != NULL) {
            alt->has_companion = true;
            alt->ss_burst = d[2] > 15 ? 15 : d[2];
            alt->ss_mult = d[3] & 3;
            alt->ss_bytes_per_interval = le16(d + 4);
            last_endpoint_ours = false;
        }
    }
    if (!have_vc)
        return -ENOENT;
    for (uint8_t s = 0; s < f->stream_count; s++)
        if (f->streams[s].header_endpoint == 0)
            f->problems |= UVC_PROBLEM_NO_HEADER;
    return 0;
}

uint32_t uvc_alt_bytes(const struct uvc_alt *a, uint8_t speed)
{
    if (a->ep_address == 0)
        return 0;
    uint32_t mps = a->max_packet & 0x7FF;
    bool iso = (a->ep_attributes & 3) == 1;
    if (speed >= 4) {
        if (!iso)
            return mps;
        if (a->has_companion && a->ss_bytes_per_interval != 0)
            return a->ss_bytes_per_interval;
        uint32_t burst = a->has_companion ? a->ss_burst : 0;
        uint32_t mult = a->has_companion ? a->ss_mult : 0;
        return mps * (burst + 1) * (mult + 1);
    }
    if (speed == 3 && iso) {
        uint32_t extra = (a->max_packet >> 11) & 3;
        if (extra == 3)
            extra = 0;                          /* reserved: one transaction */
        return mps * (extra + 1);
    }
    return mps;
}

/* (memcpy, not strlcpy: this file is also built for the host's fuzzer.) */
static void name_is(char out[8], const char *name)
{
    size_t n = strlen(name);
    memcpy(out, name, n + 1);
}

void uvc_format_name(const struct uvc_format *f, char out[8])
{
    switch (f->kind) {
    case UVC_KIND_YUY2:  name_is(out, "YUY2"); return;
    case UVC_KIND_NV12:  name_is(out, "NV12"); return;
    case UVC_KIND_MJPEG: name_is(out, "MJPEG"); return;
    default: break;
    }
    if (f->subtype == VS_FORMAT_MJPEG) {
        name_is(out, "MJPEG");
        return;
    }
    bool printable = true;
    for (int k = 0; k < 4; k++)
        if (f->guid[k] < 0x21 || f->guid[k] > 0x7E)
            printable = false;
    if (printable) {
        memcpy(out, f->guid, 4);
        out[4] = '\0';
        return;
    }
    name_is(out, "other");
}

/* --------------------------------------------------- probe and commit -- */

size_t uvc_probe_length(uint16_t bcd_uvc)
{
    if (bcd_uvc >= 0x0150)
        return 48;
    if (bcd_uvc >= 0x0110)
        return 34;
    return 26;
}

void uvc_probe_write(const struct uvc_probe *p, uint8_t *out, size_t length)
{
    memset(out, 0, length);
    if (length < 26)
        return;
    put16(out + 0, p->hint);
    out[2] = p->format_index;
    out[3] = p->frame_index;
    put32(out + 4, p->interval);
    put32(out + 18, p->max_frame_bytes);
    put32(out + 22, p->max_payload_bytes);
    if (length >= 30)
        put32(out + 26, p->clock_hz);
}

void uvc_probe_read(const uint8_t *in, size_t length, struct uvc_probe *p)
{
    memset(p, 0, sizeof *p);
    if (length < 26)
        return;
    p->hint = le16(in + 0);
    p->format_index = in[2];
    p->frame_index = in[3];
    p->interval = le32(in + 4);
    p->max_frame_bytes = le32(in + 18);
    p->max_payload_bytes = le32(in + 22);
    if (length >= 30)
        p->clock_hz = le32(in + 26);
}

/* ------------------------------------------------------- payloads -- */

void uvc_asm_init(struct uvc_assembler *a, uint32_t max_bytes, uint32_t expect_bytes, bool jpeg)
{
    memset(a, 0, sizeof *a);
    a->max_bytes = max_bytes;
    a->expect_bytes = expect_bytes;
    a->jpeg = jpeg;
}

static bool picture_good(const struct uvc_assembler *a)
{
    if (a->bad || a->fill == 0)
        return false;
    if (a->expect_bytes != 0 && a->fill != a->expect_bytes)
        return false;
    if (a->jpeg && (a->fill < 4 || a->first_have < 2 || a->first[0] != 0xFF ||
                    a->first[1] != 0xD8))
        return false;
    return true;
}

static void picture_reset(struct uvc_assembler *a)
{
    a->in_frame = false;
    a->bad = false;
    a->fill = 0;
    a->first_have = 0;
}

void uvc_asm_lost(struct uvc_assembler *a)
{
    if (a->in_frame)
        a->bad = true;
    else
        a->bad_next = true;
}

void uvc_asm_feed(struct uvc_assembler *a, const uint8_t *p, uint32_t n, struct uvc_feed *out)
{
    memset(out, 0, sizeof *out);
    if (n == 0)
        return;                                 /* nothing came this interval */
    a->payloads++;
    uint32_t hlen = p[0];
    uint8_t flags = n >= 2 ? p[1] : 0;
    uint32_t need = 2 + ((flags & UVC_HEADER_PTS) ? 4u : 0) + ((flags & UVC_HEADER_SCR) ? 6u : 0);
    if (n < 2 || hlen < need || hlen > n) {
        /* Not a payload we can read: whatever picture it belonged to is
         * damaged (its data can't be placed). */
        a->bad_headers++;
        uvc_asm_lost(a);
        return;
    }
    uint8_t fid = flags & UVC_HEADER_FID;
    if (a->in_frame && a->fid_known && fid != a->fid) {
        out->end_before = true;
        out->before_good = picture_good(a);
        out->before_bytes = a->fill;
        picture_reset(a);
    }
    a->fid = fid;
    a->fid_known = true;
    uint32_t length = n - hlen;
    if (flags & UVC_HEADER_ERR) {
        a->error_payloads++;
        if (a->in_frame || length > 0)
            a->bad = true;
        else
            a->bad_next = true;
    }
    if (length > 0) {
        if (!a->in_frame) {
            a->in_frame = true;
            a->fill = 0;
            a->first_have = 0;
            if (a->bad_next) {
                a->bad = true;
                a->bad_next = false;
            }
        }
        const uint8_t *data = p + hlen;
        if (length > a->max_bytes - a->fill) {
            if (!a->bad)
                a->overflows++;
            a->bad = true;                      /* too big for its slot */
        } else {
            for (uint32_t k = 0; a->first_have < 2 && k < length; k++)
                a->first[a->first_have++] = data[k];
            out->data = data;
            out->length = length;
            out->offset = a->fill;
            a->fill += length;
        }
    }
    if ((flags & UVC_HEADER_EOF) && a->in_frame) {
        out->end_after = true;
        out->after_good = picture_good(a);
        out->after_bytes = a->fill;
        picture_reset(a);
    }
}
