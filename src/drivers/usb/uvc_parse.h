/*
 * uvc_parse.h - reading what a USB Video Class camera says about itself
 * (its descriptors) and what it sends (its payloads). Pure code: nothing
 * here touches the hardware or the kernel's state, so it is tested on the
 * host and fuzzed (tools/fuzz/drivers, target uvc) as well as by KTESTs.
 * Every byte comes from the device and is checked before it is used.
 *
 * Sources: the USB Video Class 1.1 and 1.5 specifications ("UVC"):
 * section 3 (descriptors), 2.4.3.3 and 4.3.1 (payload headers, probe and
 * commit), and the payload format documents for uncompressed (YUY2,
 * NV12) and Motion JPEG video. Linux's uvcvideo (uvc_driver.c,
 * uvc_video.c) was read to see what real cameras do, never copied: where
 * we follow it, the comment says so.
 */
#ifndef DRIVERS_USB_UVC_PARSE_H
#define DRIVERS_USB_UVC_PARSE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define UVC_STREAMS_MAX     2       /* VideoStreaming interfaces we keep      */
#define UVC_FORMATS_MAX     8       /* per streaming interface                */
#define UVC_FRAMES_MAX      16      /* sizes per format                       */
#define UVC_INTERVALS_MAX   8       /* speeds per size                        */
#define UVC_ALTS_MAX        16      /* alternate settings per interface       */
#define UVC_UNITS_MAX       8       /* units and terminals listed             */

/* What kind of picture a format gives. */
enum uvc_kind {
    UVC_KIND_OTHER = 0,             /* one we don't read (H.264, an unknown GUID) */
    UVC_KIND_YUY2,
    UVC_KIND_NV12,
    UVC_KIND_MJPEG,
};

struct uvc_frame {
    uint8_t  index;                 /* bFrameIndex                            */
    uint16_t width, height;
    uint32_t max_bytes;             /* dwMaxVideoFrameBufferSize (0: not said) */
    uint32_t default_interval;      /* 100 ns units                           */
    bool     continuous;            /* intervals[0..2] = min, max, step       */
    uint8_t  interval_count;        /* discrete: how many in intervals        */
    uint32_t intervals[UVC_INTERVALS_MAX];
};

struct uvc_format {
    uint8_t  index;                 /* bFormatIndex                           */
    uint8_t  subtype;               /* the descriptor's (4, 6, 0x10)          */
    enum uvc_kind kind;
    uint8_t  bits_per_pixel;        /* uncompressed: bBitsPerPixel            */
    uint8_t  guid[16];              /* uncompressed and frame-based           */
    uint8_t  default_frame;
    uint8_t  frames_declared;       /* bNumFrameDescriptors                   */
    uint8_t  frame_count;           /* kept (at most UVC_FRAMES_MAX)          */
    struct uvc_frame frames[UVC_FRAMES_MAX];
};

/* One alternate setting of a streaming interface, with its endpoint. */
struct uvc_alt {
    uint8_t  alt;                   /* bAlternateSetting                      */
    uint8_t  ep_address;            /* 0: no endpoint (setting 0, isochronous) */
    uint8_t  ep_attributes;         /* bmAttributes: 1 isochronous, 2 bulk    */
    uint16_t max_packet;            /* wMaxPacketSize as it is (bits 11-12:
                                       extra transactions at high speed)     */
    uint8_t  interval;              /* bInterval                              */
    bool     has_companion;         /* a SuperSpeed endpoint companion        */
    uint8_t  ss_burst;              /* bMaxBurst                              */
    uint8_t  ss_mult;               /* bmAttributes bits 0-1 (isochronous)    */
    uint16_t ss_bytes_per_interval; /* wBytesPerInterval                      */
};

struct uvc_stream {
    uint8_t  interface;             /* bInterfaceNumber                       */
    uint8_t  header_endpoint;       /* the input header's bEndpointAddress    */
    uint8_t  terminal_link;
    uint8_t  formats_declared;      /* bNumFormats                            */
    bool     bulk;                  /* streams over a bulk endpoint           */
    uint8_t  format_count;
    struct uvc_format formats[UVC_FORMATS_MAX];
    uint8_t  alt_count;
    struct uvc_alt alts[UVC_ALTS_MAX];
};

/* A unit or terminal of the control interface, for the report. */
struct uvc_unit {
    uint8_t  subtype;               /* 2 input terminal, 3 output, 4 selector,
                                       5 processing, 6 extension unit        */
    uint8_t  id;
    uint16_t terminal_type;         /* terminals: 0x0201 camera, 0x0101 stream */
    uint32_t controls;              /* bmControls (first 4 bytes)             */
};

/* Problems found while reading (flags; the report says them). */
#define UVC_PROBLEM_TRUNCATED   (1u << 0)   /* a descriptor ran past the end  */
#define UVC_PROBLEM_TOO_MANY    (1u << 1)   /* more than we keep: some left out */
#define UVC_PROBLEM_BAD_FRAME   (1u << 2)   /* a frame descriptor that lies   */
#define UVC_PROBLEM_ORPHAN      (1u << 3)   /* a frame without its format     */
#define UVC_PROBLEM_NO_HEADER   (1u << 4)   /* a streaming interface without
                                               an input header                */

struct uvc_function {
    uint8_t  vc_interface;          /* the VideoControl interface             */
    uint16_t bcd_uvc;               /* 0x0100, 0x0110, 0x0150                 */
    uint32_t clock_hz;              /* dwClockFrequency (UVC 1.0/1.1)         */
    uint8_t  camera_terminal;       /* its id, 0: none                        */
    uint32_t camera_controls;       /* its bmControls                         */
    uint8_t  status_endpoint;       /* the control interface's interrupt IN   */
    uint8_t  unit_count;
    struct uvc_unit units[UVC_UNITS_MAX];
    uint8_t  stream_count;
    struct uvc_stream streams[UVC_STREAMS_MAX];
    uint32_t problems;              /* UVC_PROBLEM_*                          */
};

/* Camera terminal control D18: the privacy shutter (UVC 1.1 table 3-6),
 * read with GET_CUR of CT_PRIVACY_CONTROL. */
#define UVC_CT_PRIVACY_BIT      (1u << 18)
#define UVC_CT_PRIVACY_CONTROL  0x11

/* Read a configuration descriptor (`length` bytes, as the device gave
 * it). 0 and *out filled when it has a video function; -ENOENT when it
 * has none; -EINVAL when the descriptor can't be read at all. Never reads
 * outside [c, c + length). */
int  uvc_parse_config(const uint8_t *c, size_t length, struct uvc_function *out);

/* Does this configuration hold a VideoControl interface? (Cheap; used by
 * the USB driver before it keeps the whole descriptor.) */
bool uvc_has_video(const uint8_t *c, size_t length);

/* The bytes an alternate setting's endpoint moves per service interval
 * at `speed` (the xHCI numbers: 1 full, 2 low, 3 high, 4+ SuperSpeed):
 * the room one isochronous TD has. 0 for a setting with no endpoint. */
uint32_t uvc_alt_bytes(const struct uvc_alt *a, uint8_t speed);

/* A format's name for the report: "YUY2", "NV12", "MJPEG", "H264", or
 * the GUID's first four characters when printable, else "other". */
void uvc_format_name(const struct uvc_format *f, char out[8]);

/* --------------------------------------------------- probe and commit -- */

/* The video probe and commit control (UVC 1.5 table 4-75): 26 bytes in
 * UVC 1.0, 34 in 1.1, 48 in 1.5. We keep the fields we use. */
#define UVC_PROBE_MAX           48

struct uvc_probe {
    uint16_t hint;                  /* bmHint                                 */
    uint8_t  format_index;
    uint8_t  frame_index;
    uint32_t interval;              /* dwFrameInterval, 100 ns                */
    uint32_t max_frame_bytes;       /* dwMaxVideoFrameSize                    */
    uint32_t max_payload_bytes;     /* dwMaxPayloadTransferSize               */
    uint32_t clock_hz;              /* 1.1+                                   */
};

/* The probe's length for a function of version bcd_uvc. */
size_t uvc_probe_length(uint16_t bcd_uvc);
/* Write p into `out` (uvc_probe_length bytes; the rest zero). */
void uvc_probe_write(const struct uvc_probe *p, uint8_t *out, size_t length);
/* Read what the camera answered (`length` bytes). */
void uvc_probe_read(const uint8_t *in, size_t length, struct uvc_probe *p);

/* ------------------------------------------------------- payloads -- */

/* The payload header (UVC 1.5 section 2.4.3.3). */
#define UVC_HEADER_FID   (1u << 0)  /* frame id: flips at each new picture    */
#define UVC_HEADER_EOF   (1u << 1)  /* the last payload of a picture          */
#define UVC_HEADER_PTS   (1u << 2)
#define UVC_HEADER_SCR   (1u << 3)
#define UVC_HEADER_ERR   (1u << 6)  /* the camera says this payload is damaged */
#define UVC_HEADER_EOH   (1u << 7)

/*
 * Putting pictures together from payloads. The assembler only decides;
 * the caller copies (the data goes straight into the picture's slot, no
 * copy in between). A picture ends at a payload with EOF, or when the
 * frame id flips (cameras that never set EOF). It is good when nothing
 * was wrong: no damaged payload, no packet lost, it fit, and its size is
 * right (exactly `expect` bytes for an uncompressed one; a JPEG must
 * start with FF D8).
 */
struct uvc_assembler {
    uint32_t max_bytes;             /* room for one picture                   */
    uint32_t expect_bytes;          /* uncompressed: its exact size; else 0   */
    bool     jpeg;
    /* State */
    bool     in_frame;
    bool     fid_known;
    uint8_t  fid;
    bool     bad;                   /* the picture being put together         */
    bool     bad_next;              /* a packet was lost between pictures     */
    uint32_t fill;
    uint8_t  first[2];
    uint8_t  first_have;
    /* Counts (for the report and the tests) */
    uint64_t payloads, bad_headers, error_payloads, overflows;
};

struct uvc_feed {
    /* A picture ended before this payload's data (the frame id flipped). */
    bool     end_before, before_good;
    uint32_t before_bytes;
    /* Copy `length` bytes from `data` to `offset` in the current picture. */
    const uint8_t *data;
    uint32_t length, offset;
    /* A picture ended with this payload (EOF). */
    bool     end_after, after_good;
    uint32_t after_bytes;
};

void uvc_asm_init(struct uvc_assembler *a, uint32_t max_bytes, uint32_t expect_bytes, bool jpeg);
/* One payload of `n` bytes (an isochronous TD's or a bulk transfer's). */
void uvc_asm_feed(struct uvc_assembler *a, const uint8_t *p, uint32_t n, struct uvc_feed *out);
/* Packets were lost (missed service, a transaction error): the picture
 * being put together is damaged, or the next one if none is. */
void uvc_asm_lost(struct uvc_assembler *a);

#endif
