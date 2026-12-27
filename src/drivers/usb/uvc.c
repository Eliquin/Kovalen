/*
 * uvc.c - USB Video Class cameras (the laptop's webcam): the driver
 * between the xHCI controller (xhci.c, through usb_video.h) and the
 * camera layer (drivers/camera/camera.c). docs/CAMERA.md is the whole
 * picture; the UVC 1.1 and 1.5 specifications are the source.
 *
 * WHAT IT DOES
 *  - uvc_attach: a device with a video function was plugged in (or was
 *    there at boot). Its configuration descriptor is read (uvc_parse.c),
 *    the mode we would use is worked out, and the camera is registered
 *    with the camera layer - also when none of its formats can be shown,
 *    so `camera report` lists it and says why.
 *  - negotiate: the camera is asked for a mode with PROBE and COMMIT
 *    (UVC 1.5 section 4.3.1.1): we SET_CUR the probe with the format, size
 *    and frame interval we want, GET_CUR what the camera makes of it, and
 *    COMMIT that. The camera answers with the biggest picture and the
 *    bytes per service interval it needs, which choose the alternate
 *    setting (the bus time it reserves).
 *  - start: the alternate setting is selected and the isochronous
 *    endpoint runs (xhci.c). Each service interval's bytes are a payload:
 *    the assembler (uvc_parse.c) finds where pictures begin and end, and
 *    the data goes straight into the program's slot (camera_sink_write).
 *  - stop: the endpoint is stopped and alternate setting 0 selected
 *    again: the camera stops sending and its light goes off.
 *
 * CHOOSING THE MODE (abi/camera.h): the largest picture up to the wish
 * (default 1280x720) that comes at 15 frames a second or more,
 * uncompressed (YUY2, NV12) where the bus has the room for it - a picture
 * of 640x480 or more - else Motion JPEG; failing both, whatever comes
 * closest. The bus's room is the largest alternate setting's bytes per
 * service interval times the intervals a second (high speed: 8000 at an
 * interval of one microframe), less 10% for the payload headers.
 *
 * THE CAMERA'S OWN WORD: everything it says is checked (uvc_parse.c for
 * the descriptors and payloads). Its probe answer must name the format
 * and size we asked for, a picture size within CAMERA_FRAME_MAX_BYTES and
 * a payload size an alternate setting can carry. Some cameras ask for
 * more bytes per interval than any setting has for an uncompressed
 * format; then we work out what the picture really needs (Linux's
 * uvc_video.c does the same for cameras with its FIX_BANDWIDTH quirk; we
 * do it for every uncompressed format, since the need is exact there).
 *
 * LOCKS: the camera's `lock` (a mutex) orders negotiate, start, stop and
 * the shutter read; it is taken before the controller's lock (inside
 * usbv_*), never after. The payload callbacks run with the controller's
 * lock held and take no lock of ours: the assembler and the sink are set
 * before the stream starts and left alone until it has stopped.
 * uvc_detach (controller's lock held) only marks and unregisters.
 */
#include "drivers/usb/usb_video.h"
#include "drivers/usb/uvc_parse.h"
#include "drivers/camera/camera.h"
#include "sync/mutex.h"
#include "mm/kheap.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include <stdarg.h>
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/panic.h"

/* Class-specific requests (UVC 1.5 table A-8) and controls. */
#define UVC_SET_CUR         0x01
#define UVC_GET_CUR         0x81
#define VS_PROBE_CONTROL    0x01
#define VS_COMMIT_CONTROL   0x02
#define TYPE_CLASS_IN       0xA1        /* class, interface, device to host */
#define TYPE_CLASS_OUT      0x21

#define DEFAULT_WIDTH       1280u
#define DEFAULT_HEIGHT      720u
#define DEFAULT_FPS         30u
#define MIN_GOOD_FPS        15u
#define MIN_UNCOMPRESSED_AREA (640u * 480u)

struct uvc_camera {
    struct camera_device dev;           /* registered with the camera layer */
    uint32_t refs;                      /* atomic                           */
    struct usbv *v;
    uint8_t *config;
    size_t   config_length;
    struct uvc_function *fn;
    uint8_t  speed, port;
    bool     gone;                      /* atomic: unplugged or broken      */
    struct mutex lock;                  /* see LOCKS                        */
    /* The mode agreed (lock): */
    bool     negotiated;
    uint8_t  stream_index, format_index_kept;
    const struct uvc_format *format;
    const struct uvc_frame *frame;
    struct uvc_probe probe;
    const struct uvc_alt *alt;
    uint32_t frame_bytes, expect_bytes;
    bool     streaming;
    /* The stream (see LOCKS): */
    struct camera_sink *sink;
    struct uvc_assembler as;
    uint64_t lost;
    uint64_t payloads;                  /* this stream's, before any failure */
    /* ONE TRANSACTION ONLY (K715, atomic: set by on_failed on the
     * controller's thread, read by negotiate under the lock). The
     * Legion's controller refused every Isoch TRB on a setting of 3 x
     * 1020 bytes a microframe, whatever the TRB's form. A stream on a
     * setting of more than one transaction a service interval that ends
     * before ANY payload came sets it; from then on, for the device's
     * life, only one-transaction settings are chosen (a smaller picture,
     * or MJPEG). `camera report` says so. */
    bool     single_only;
};

static struct uvc_camera *camera_of(struct camera_device *dev)
{
    return (struct uvc_camera *)dev;    /* dev is the first member */
}

static void camera_get(struct camera_device *dev)
{
    __atomic_add_fetch(&camera_of(dev)->refs, 1, __ATOMIC_ACQ_REL);
}

static void camera_put(struct camera_device *dev)
{
    struct uvc_camera *c = camera_of(dev);
    uint32_t left = __atomic_sub_fetch(&c->refs, 1, __ATOMIC_ACQ_REL);
    KASSERT(left != UINT32_MAX);
    if (left != 0)
        return;
    usbv_release(c->v);
    kfree(c->fn);
    kfree(c->config);
    kfree(c);
}

/* ------------------------------------------------- choosing a mode -- */

static uint32_t intervals_per_second(const struct uvc_alt *a, uint8_t speed)
{
    uint32_t b = a->interval == 0 ? 1 : a->interval > 16 ? 16 : a->interval;
    uint32_t base = speed >= USBV_SPEED_HIGH ? 8000 : 1000;
    return base >> (b - 1) ? base >> (b - 1) : 1;
}

/* Does setting `a` carry one transaction a service interval (no high-
 * bandwidth multiplier, no SuperSpeed burst)? */
static bool one_transaction(const struct uvc_alt *a, uint8_t speed)
{
    return uvc_alt_bytes(a, speed) <= (uint32_t)(a->max_packet & 0x7FF);
}

/* The bytes a second the best alternate setting carries (isochronous,
 * at most a page a service interval: PLAN.md K692), and that setting.
 * `single`: one-transaction settings only (ONE TRANSACTION ONLY). */
static uint64_t bus_room(const struct uvc_stream *s, uint8_t speed, bool single,
                         const struct uvc_alt **best)
{
    uint64_t room = 0;
    *best = NULL;
    for (uint8_t i = 0; i < s->alt_count; i++) {
        const struct uvc_alt *a = &s->alts[i];
        if ((a->ep_attributes & 3) != 1)
            continue;
        if (single && !one_transaction(a, speed))
            continue;
        uint32_t bytes = uvc_alt_bytes(a, speed);
        if (bytes == 0 || bytes > 4096)
            continue;
        uint64_t r = (uint64_t)bytes * intervals_per_second(a, speed);
        if (r > room) {
            room = r;
            *best = a;
        }
    }
    return room - room / 10;
}

static uint32_t format_flag(enum uvc_kind kind)
{
    switch (kind) {
    case UVC_KIND_YUY2:  return CAMERA_FORMAT_YUY2;
    case UVC_KIND_NV12:  return CAMERA_FORMAT_NV12;
    case UVC_KIND_MJPEG: return CAMERA_FORMAT_MJPEG;
    default:             return 0;
    }
}

/* The size of one uncompressed picture. */
static uint32_t picture_bytes(const struct uvc_format *f, const struct uvc_frame *fr)
{
    return (uint32_t)((uint64_t)fr->width * fr->height * f->bits_per_pixel / 8);
}

/* The frame interval of `fr` closest to `want` (100 ns) without being
 * shorter, else its shortest. */
static uint32_t pick_interval(const struct uvc_frame *fr, uint32_t want)
{
    if (fr->continuous) {
        uint32_t lo = fr->intervals[0], hi = fr->intervals[1], step = fr->intervals[2];
        if (want <= lo)
            return lo;
        if (want >= hi)
            return hi;
        if (step == 0)
            return want;
        uint32_t n = (want - lo + step - 1) / step;
        uint64_t v = (uint64_t)lo + (uint64_t)n * step;
        return v > hi ? hi : (uint32_t)v;
    }
    uint32_t best = 0, shortest = UINT32_MAX;
    for (uint8_t i = 0; i < fr->interval_count; i++) {
        uint32_t v = fr->intervals[i];
        if (v < shortest)
            shortest = v;
        if (v >= want && (best == 0 || v < best))
            best = v;
    }
    return best != 0 ? best : shortest;
}

/* The intervals of `fr` from short to long, at most `max`: the speeds to
 * try when the bus has no room for the fastest. */
static size_t intervals_of(const struct uvc_frame *fr, uint32_t first, uint32_t *out, size_t max)
{
    size_t n = 0;
    if (fr->continuous) {
        static const uint32_t fps[] = { 30, 25, 20, 15, 10, 5 };
        for (size_t i = 0; i < sizeof fps / sizeof fps[0] && n < max; i++) {
            uint32_t v = pick_interval(fr, 10000000u / fps[i]);
            if (v >= first && (n == 0 || v != out[n - 1]))
                out[n++] = v;
        }
        return n;
    }
    for (uint8_t i = 0; i < fr->interval_count && n < max; i++)
        if (fr->intervals[i] >= first)
            out[n++] = fr->intervals[i];
    for (size_t i = 1; i < n; i++)              /* sort, short first */
        for (size_t j = i; j > 0 && out[j] < out[j - 1]; j--) {
            uint32_t t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return n;
}

struct choice {
    const struct uvc_format *format;
    const struct uvc_frame *frame;
    uint32_t interval;
    uint8_t  stream;
};

static uint32_t fps_of(uint32_t interval)
{
    return interval == 0 ? 0 : 10000000u / interval;
}

/* Is `a` better than `b` (both may be empty)? Bigger picture first (up
 * to the wish), then speed (up to the wish). */
static bool better(const struct choice *a, const struct choice *b, uint32_t want_fps)
{
    if (a->frame == NULL)
        return false;
    if (b->frame == NULL)
        return true;
    uint32_t fa = fps_of(a->interval), fb = fps_of(b->interval);
    if (fa > want_fps)
        fa = want_fps;
    if (fb > want_fps)
        fb = want_fps;
    uint64_t area_a = (uint64_t)a->frame->width * a->frame->height;
    uint64_t area_b = (uint64_t)b->frame->width * b->frame->height;
    if (area_a != area_b)
        return area_a > area_b;
    return fa > fb;
}

/*
 * The mode for `wish` (CHOOSING THE MODE). Pure: reads the parsed
 * descriptors only. False when nothing can be shown.
 */
static bool choose(const struct uvc_function *fn, uint8_t speed, bool single,
                   const struct camera_config *wish, struct choice *out)
{
    uint32_t max_w = wish != NULL && wish->width != 0 ? wish->width : DEFAULT_WIDTH;
    uint32_t max_h = wish != NULL && wish->height != 0 ? wish->height : DEFAULT_HEIGHT;
    uint32_t want_fps = wish != NULL && wish->fps != 0 ? wish->fps : DEFAULT_FPS;
    uint32_t formats = wish != NULL && wish->formats != 0 ? wish->formats : CAMERA_FORMATS_KNOWN;
    struct choice raw = { 0 }, mjpeg = { 0 }, any = { 0 };
    for (uint8_t s = 0; s < fn->stream_count; s++) {
        const struct uvc_stream *st = &fn->streams[s];
        if (st->bulk)
            continue;                           /* PLAN.md K693 */
        const struct uvc_alt *best;
        uint64_t room = bus_room(st, speed, single, &best);
        if (best == NULL)
            continue;
        for (uint8_t f = 0; f < st->format_count; f++) {
            const struct uvc_format *fmt = &st->formats[f];
            if ((format_flag(fmt->kind) & formats) == 0)
                continue;
            bool uncompressed = fmt->kind != UVC_KIND_MJPEG;
            for (uint8_t k = 0; k < fmt->frame_count; k++) {
                const struct uvc_frame *fr = &fmt->frames[k];
                if (fr->width > max_w || fr->height > max_h || fr->width > CAMERA_WIDTH_MAX ||
                    fr->height > CAMERA_HEIGHT_MAX || (fr->width & 1) != 0)
                    continue;
                uint32_t bytes = uncompressed ? picture_bytes(fmt, fr) : fr->max_bytes;
                if (bytes > CAMERA_FRAME_MAX_BYTES)
                    continue;
                uint32_t list[UVC_INTERVALS_MAX + 6];
                size_t n = intervals_of(fr, pick_interval(fr, 10000000u / want_fps), list,
                                        sizeof list / sizeof list[0]);
                for (size_t i = 0; i < n; i++) {
                    if (uncompressed && (uint64_t)bytes * fps_of(list[i]) > room)
                        continue;               /* no room on the bus at this speed */
                    struct choice c = { fmt, fr, list[i], s };
                    if (fps_of(list[i]) >= MIN_GOOD_FPS) {
                        struct choice *slot = uncompressed ? &raw : &mjpeg;
                        if (better(&c, slot, want_fps))
                            *slot = c;
                    }
                    if (better(&c, &any, want_fps))
                        any = c;
                    break;                      /* the fastest that fits */
                }
            }
        }
    }
    bool sized = wish != NULL && wish->width != 0;
    /* One transaction only: an uncompressed picture whose need we know
     * exactly, before MJPEG, whose payload size the camera names (and may
     * name more than one transaction carries). */
    if (raw.frame != NULL &&
        (sized || single ||
         (uint64_t)raw.frame->width * raw.frame->height >= MIN_UNCOMPRESSED_AREA ||
         mjpeg.frame == NULL))
        *out = raw;
    else if (mjpeg.frame != NULL)
        *out = mjpeg;
    else if (any.frame != NULL)
        *out = any;
    else
        return false;
    return true;
}

static const char *kind_name(enum uvc_kind kind)
{
    switch (kind) {
    case UVC_KIND_YUY2:  return "YUY2";
    case UVC_KIND_NV12:  return "NV12";
    case UVC_KIND_MJPEG: return "MJPEG";
    default:             return "other";
    }
}

static void describe_choice(const struct choice *c, char *out, size_t size)
{
    uint32_t fps100 = c->interval ? (uint32_t)(1000000000ull / c->interval) : 0;
    ksnprintf(out, size, "%s %ux%u at %u.%02u frames a second", kind_name(c->format->kind),
              c->frame->width, c->frame->height, fps100 / 100, fps100 % 100);
}

/* --------------------------------------------------- negotiating -- */

static int probe_io(struct uvc_camera *c, uint8_t request, uint8_t selector, uint8_t interface,
                    struct uvc_probe *p)
{
    uint8_t buf[UVC_PROBE_MAX];
    size_t length = uvc_probe_length(c->fn->bcd_uvc);
    if (request == UVC_SET_CUR) {
        uvc_probe_write(p, buf, length);
        return usbv_control(c->v, TYPE_CLASS_OUT, UVC_SET_CUR, (uint16_t)(selector << 8),
                            interface, buf, (uint16_t)length);
    }
    int err = usbv_control(c->v, TYPE_CLASS_IN, request, (uint16_t)(selector << 8), interface,
                           buf, (uint16_t)length);
    if (err == 0)
        uvc_probe_read(buf, length, p);
    return err;
}

/* The smallest isochronous setting that carries `bytes` per interval
 * (and fits a page: K692); `single`: one-transaction ones only. */
static const struct uvc_alt *alt_for(const struct uvc_stream *s, uint8_t speed, bool single,
                                     uint32_t bytes)
{
    const struct uvc_alt *pick = NULL;
    for (uint8_t i = 0; i < s->alt_count; i++) {
        const struct uvc_alt *a = &s->alts[i];
        uint32_t have = uvc_alt_bytes(a, speed);
        if ((a->ep_attributes & 3) != 1 || have < bytes || have > 4096)
            continue;
        if (single && !one_transaction(a, speed))
            continue;
        if (pick == NULL || have < uvc_alt_bytes(pick, speed))
            pick = a;
    }
    return pick;
}

static int negotiate(struct camera_device *dev, const struct camera_config *wish,
                     struct camera_mode *mode)
{
    struct uvc_camera *c = camera_of(dev);
    struct choice ch;
    bool single = __atomic_load_n(&c->single_only, __ATOMIC_ACQUIRE);
    if (!choose(c->fn, c->speed, single, wish, &ch))
        return -ENOSYS;
    mutex_lock(&c->lock);
    int err = 0;
    if (__atomic_load_n(&c->gone, __ATOMIC_ACQUIRE)) {
        err = -ENODEV;
        goto out;
    }
    if (c->streaming) {
        err = -EBUSY;
        goto out;
    }
    const struct uvc_stream *st = &c->fn->streams[ch.stream];
    struct uvc_probe p = {
        .hint = 1,                              /* keep the frame interval */
        .format_index = ch.format->index,
        .frame_index = ch.frame->index,
        .interval = ch.interval,
    };
    err = probe_io(c, UVC_SET_CUR, VS_PROBE_CONTROL, st->interface, &p);
    struct uvc_probe got;
    if (err == 0)
        err = probe_io(c, UVC_GET_CUR, VS_PROBE_CONTROL, st->interface, &got);
    if (err != 0) {
        klog_warn("Camera %04x:%04x: the camera didn't answer the probe (%s)",
                  c->dev.vendor, c->dev.product, error_name(err));
        err = err == -ENODEV ? -ENODEV : -EIO;
        goto out;
    }
    /* What the camera made of it must be what we asked for. */
    if (got.format_index != p.format_index || got.frame_index != p.frame_index) {
        klog_warn("Camera %04x:%04x: the probe came back as format %u size %u (asked %u, %u)",
                  c->dev.vendor, c->dev.product, got.format_index, got.frame_index,
                  p.format_index, p.frame_index);
        err = -EIO;
        goto out;
    }
    if (got.interval == 0)
        got.interval = ch.interval;
    bool uncompressed = ch.format->kind != UVC_KIND_MJPEG;
    uint32_t exact = uncompressed ? picture_bytes(ch.format, ch.frame) : 0;
    uint32_t frame_bytes = uncompressed ? exact : got.max_frame_bytes;
    if (!uncompressed && ch.frame->max_bytes > frame_bytes)
        frame_bytes = ch.frame->max_bytes;
    if (frame_bytes == 0)                       /* JPEG, nothing said: generous */
        frame_bytes = ch.frame->width * ch.frame->height * 2u;
    if (frame_bytes > CAMERA_FRAME_MAX_BYTES) {
        if (uncompressed) {
            err = -ENOSYS;
            goto out;
        }
        frame_bytes = CAMERA_FRAME_MAX_BYTES;   /* a bigger JPEG is dropped as damaged */
    }
    uint32_t payload = got.max_payload_bytes;
    const struct uvc_alt *alt = payload != 0 ? alt_for(st, c->speed, single, payload) : NULL;
    if (alt == NULL && uncompressed) {
        /* THE CAMERA'S OWN WORD: what the picture really needs a
         * service interval, plus a 12-byte header. */
        const struct uvc_alt *best;
        (void)bus_room(st, c->speed, single, &best);
        if (best != NULL) {
            uint64_t per_second = (uint64_t)exact * 10000000u / got.interval;
            uint64_t need = per_second / intervals_per_second(best, c->speed) + 1 + 12;
            alt = need <= 4096 ? alt_for(st, c->speed, single, (uint32_t)need) : NULL;
        }
    }
    if (alt == NULL) {
        klog_warn("Camera %04x:%04x: it asks for %u bytes a service interval; no setting "
                  "carries that", c->dev.vendor, c->dev.product, payload);
        err = -ENOSYS;
        goto out;
    }
    err = probe_io(c, UVC_SET_CUR, VS_COMMIT_CONTROL, st->interface, &got);
    if (err != 0) {
        klog_warn("Camera %04x:%04x: the camera refused the commit (%s)",
                  c->dev.vendor, c->dev.product, error_name(err));
        err = err == -ENODEV ? -ENODEV : -EIO;
        goto out;
    }
    c->negotiated = true;
    c->stream_index = ch.stream;
    c->format = ch.format;
    c->frame = ch.frame;
    c->probe = got;
    c->alt = alt;
    c->frame_bytes = frame_bytes;
    c->expect_bytes = exact;
    memset(mode, 0, sizeof *mode);
    mode->format = format_flag(ch.format->kind);
    mode->width = ch.frame->width;
    mode->height = ch.frame->height;
    mode->interval_100ns = got.interval;
    mode->stride = ch.format->kind == UVC_KIND_YUY2 ? ch.frame->width * 2u
                 : ch.format->kind == UVC_KIND_NV12 ? ch.frame->width : 0;
    mode->frame_bytes = frame_bytes;
out:
    mutex_unlock(&c->lock);
    return err;
}

/* -------------------------------------------------------- streaming -- */

static void on_payload(void *context, const uint8_t *data, uint32_t length)
{
    struct uvc_camera *c = context;
    c->payloads++;
    struct uvc_feed f;
    uvc_asm_feed(&c->as, data, length, &f);
    if (f.end_before)
        camera_sink_done(c->sink, f.before_bytes, f.before_good);
    if (f.length != 0)
        camera_sink_write(c->sink, f.offset, f.data, f.length);
    if (f.end_after)
        camera_sink_done(c->sink, f.after_bytes, f.after_good);
}

static void on_lost(void *context)
{
    struct uvc_camera *c = context;
    c->lost++;
    uvc_asm_lost(&c->as);
}

static void on_failed(void *context, const char *why, bool refused)
{
    struct uvc_camera *c = context;
    klog_warn("Camera %04x:%04x: %s; its picture stops", c->dev.vendor, c->dev.product, why);
    /* ONE TRANSACTION ONLY: the controller refused a multi-transaction
     * setting's transfers and nothing ever came. (c->alt is the stream's:
     * set before the start, changed only by a negotiate, which can't run
     * while it streams.) */
    if (refused && c->payloads == 0 && c->alt != NULL && !one_transaction(c->alt, c->speed) &&
        !__atomic_exchange_n(&c->single_only, true, __ATOMIC_ACQ_REL))
        klog_warn("Camera %04x:%04x: nothing came on setting %u (%u bytes a service interval, "
                  "more than one transaction); from its next start only one-transaction "
                  "settings are used (a smaller picture)", c->dev.vendor, c->dev.product,
                  c->alt->alt, uvc_alt_bytes(c->alt, c->speed));
    camera_sink_failed(c->sink, why);
}

static int start(struct camera_device *dev, struct camera_sink *sink)
{
    struct uvc_camera *c = camera_of(dev);
    mutex_lock(&c->lock);
    int err;
    if (__atomic_load_n(&c->gone, __ATOMIC_ACQUIRE))
        err = -ENODEV;
    else if (c->streaming)
        err = -EBUSY;
    else if (!c->negotiated)
        err = -EINVAL;
    else {
        const struct uvc_stream *st = &c->fn->streams[c->stream_index];
        c->sink = sink;
        c->lost = 0;
        c->payloads = 0;
        uvc_asm_init(&c->as, c->frame_bytes, c->expect_bytes, c->format->kind == UVC_KIND_MJPEG);
        struct usbv_stream_params p = {
            .interface = st->interface,
            .alt = c->alt->alt,
            .ep_address = c->alt->ep_address,
            .max_packet = c->alt->max_packet,
            .interval = c->alt->interval,
            .ss_burst = c->alt->ss_burst,
            .ss_mult = c->alt->ss_mult,
            .bytes_per_interval = uvc_alt_bytes(c->alt, c->speed),
        };
        struct usbv_sink s = { c, on_payload, on_lost, on_failed };
        err = usbv_stream_start(c->v, &p, &s);
        if (err == 0)
            c->streaming = true;
        else
            c->sink = NULL;
        c->negotiated = false;                  /* a new start negotiates again */
    }
    mutex_unlock(&c->lock);
    return err;
}

static void stop(struct camera_device *dev)
{
    struct uvc_camera *c = camera_of(dev);
    mutex_lock(&c->lock);
    if (c->streaming) {
        usbv_stream_stop(c->v);
        c->streaming = false;
        c->sink = NULL;
    }
    mutex_unlock(&c->lock);
}

static int shutter(struct camera_device *dev, bool *closed)
{
    struct uvc_camera *c = camera_of(dev);
    if (!(c->fn->camera_controls & UVC_CT_PRIVACY_BIT) || c->fn->camera_terminal == 0)
        return -ENOSYS;
    uint8_t value = 0;
    mutex_lock(&c->lock);
    int err = __atomic_load_n(&c->gone, __ATOMIC_ACQUIRE) ? -ENODEV :
        usbv_control(c->v, TYPE_CLASS_IN, UVC_GET_CUR, UVC_CT_PRIVACY_CONTROL << 8,
                     (uint16_t)(c->fn->camera_terminal << 8 | c->fn->vc_interface), &value, 1);
    mutex_unlock(&c->lock);
    if (err == 0)
        *closed = value != 0;
    return err == -EPIPE ? -ENOSYS : err;
}

/* ----------------------------------------------------------- report -- */

struct text {
    char  *out;
    size_t size, len;
};

KPRINTF_FORMAT(2, 3)
static void put(struct text *t, const char *fmt, ...)
{
    if (t->len + 1 >= t->size)
        return;
    va_list ap;
    va_start(ap, fmt);
    size_t n = kvsnprintf(t->out + t->len, t->size - t->len, fmt, ap);
    va_end(ap);
    t->len += n < t->size - t->len ? n : t->size - t->len - 1;
}

static const char *speed_text(uint8_t speed)
{
    switch (speed) {
    case USBV_SPEED_LOW:  return "low speed";
    case USBV_SPEED_FULL: return "full speed";
    case USBV_SPEED_HIGH: return "high speed";
    default:              return "SuperSpeed";
    }
}

static void put_fps(struct text *t, uint32_t interval)
{
    uint32_t fps100 = interval ? (uint32_t)(1000000000ull / interval) : 0;
    if (fps100 % 100 == 0)
        put(t, "%u", fps100 / 100);
    else
        put(t, "%u.%02u", fps100 / 100, fps100 % 100);
}

/* What the last stream met (usb_video.h, struct usbv_stats): the counts
 * the owner's report on real hardware sends back. */
static void put_stream_stats(struct text *t, struct uvc_camera *c)
{
    struct usbv_stats st;
    usbv_stream_stats(c->v, &st);
    if (st.streams == 0) {
        put(t, "  no stream since it came\n");
        return;
    }
    put(t, "  last stream (%lu since it came): %lu intervals delivered, %lu missed, "
        "%lu without an event, %lu ring overruns\n", (unsigned long)st.streams,
        (unsigned long)st.completed, (unsigned long)st.missed, (unsigned long)st.unreported,
        (unsigned long)st.ring_overruns);
    put(t, "    errors: %lu transaction, %lu babble, %lu data buffer, %lu isoch overrun, "
        "%lu bandwidth overrun, %lu TRB Error, %lu other (last code %u); "
        "endpoint started again %u time%s (%u found halted with no event)\n",
        (unsigned long)st.transaction,
        (unsigned long)st.babble, (unsigned long)st.data_buffer,
        (unsigned long)st.isoch_overrun, (unsigned long)st.bandwidth_overrun,
        (unsigned long)st.trb_errors, (unsigned long)st.other_errors, st.last_error_code,
        st.restarts, st.restarts == 1 ? "" : "s", st.silent_halts);
    if (st.have_bad_trb && st.bad_slot == UINT32_MAX)
        put(t, "    the first TRB Error named no TRB of the ring; endpoint state %u\n",
            st.bad_state);
    else if (st.have_bad_trb)
        put(t, "    the first TRB the controller refused: ring slot %u%s, address offset "
            "%03x, %08x %08x, endpoint state %u\n", st.bad_slot,
            st.bad_slot == 255 ? " (the Link TRB)" : "", st.bad_trb[0], st.bad_trb[2],
            st.bad_trb[3], st.bad_state);
    if (st.have_bad_trb)
        put(t, "    its event %08x %08x; the endpoint's context as the controller holds it "
            "%08x %08x %08x\n", st.bad_event[0], st.bad_event[1], st.bad_ep_ctx[0],
            st.bad_ep_ctx[1], st.bad_ep_ctx[2]);
    put(t, "    Isoch TRB form %u (%s)\n", st.variant,
        st.variant == 0 ? "as Linux: BEI on 7 of 8" : st.variant == 1 ? "no BEI"
                                                     : "no BEI, no ISP");
    if (st.stop_retries != 0 || st.alt0_failures != 0)
        put(t, "    turning off: Stop Endpoint said \"context state\" while running %u "
            "time%s; alternate setting 0 refused %u time%s (last code %u)\n",
            st.stop_retries, st.stop_retries == 1 ? "" : "s", st.alt0_failures,
            st.alt0_failures == 1 ? "" : "s", st.alt0_code);
    if (st.ended[0] != '\0')
        put(t, "    it ended on its own: %s\n", st.ended);
}

static void report(struct camera_device *dev, char *out, size_t size)
{
    struct uvc_camera *c = camera_of(dev);
    const struct uvc_function *fn = c->fn;
    struct text t = { out, size, strnlen(out, size) };
    put(&t, "USB video device %04x:%04x on port %u, %s, UVC %x.%02x%s\n", c->dev.vendor,
        c->dev.product, c->port, speed_text(c->speed), fn->bcd_uvc >> 8, fn->bcd_uvc & 0xFF,
        __atomic_load_n(&c->gone, __ATOMIC_ACQUIRE) ? " (gone)" : "");
    put(&t, "  control interface %u, clock %u Hz, status endpoint %s\n", fn->vc_interface,
        fn->clock_hz, fn->status_endpoint ? "yes" : "none");
    for (uint8_t u = 0; u < fn->unit_count; u++) {
        const struct uvc_unit *un = &fn->units[u];
        static const char *names[] = { "?", "?", "input terminal", "output terminal",
                                       "selector unit", "processing unit", "extension unit" };
        put(&t, "  %s %u", names[un->subtype < 7 ? un->subtype : 0], un->id);
        if (un->terminal_type)
            put(&t, " type %04x%s", un->terminal_type,
                un->terminal_type == 0x0201 ? " (camera)" : "");
        if (un->controls)
            put(&t, " controls %08x", un->controls);
        put(&t, "\n");
    }
    if (fn->camera_terminal == 0)
        put(&t, "  privacy shutter: no camera terminal\n");
    else if (!(fn->camera_controls & UVC_CT_PRIVACY_BIT))
        put(&t, "  privacy shutter: not reported by the camera\n");
    else {
        bool closed = false;
        int err = shutter(dev, &closed);
        if (err == 0)
            put(&t, "  privacy shutter: reported; now %s\n", closed ? "CLOSED" : "open");
        else
            put(&t, "  privacy shutter: reported; reading it failed (%s)\n", error_name(err));
    }
    for (uint8_t s = 0; s < fn->stream_count; s++) {
        const struct uvc_stream *st = &fn->streams[s];
        put(&t, "  streaming interface %u: %s, endpoint %02x, %u format%s (%u said)\n",
            st->interface, st->bulk ? "bulk" : "isochronous", st->header_endpoint,
            st->format_count, st->format_count == 1 ? "" : "s", st->formats_declared);
        for (uint8_t a = 0; a < st->alt_count; a++) {
            const struct uvc_alt *al = &st->alts[a];
            if (al->ep_address == 0) {
                put(&t, "    setting %u: no endpoint\n", al->alt);
                continue;
            }
            put(&t, "    setting %u: endpoint %02x %s, max packet %u x %u, interval %u, "
                "%u bytes a service interval", al->alt, al->ep_address,
                (al->ep_attributes & 3) == 1 ? "isochronous" : "bulk", al->max_packet & 0x7FF,
                ((al->max_packet >> 11) & 3) + 1, al->interval, uvc_alt_bytes(al, c->speed));
            if (al->has_companion)
                put(&t, " (burst %u, mult %u, %u bytes)", al->ss_burst, al->ss_mult,
                    al->ss_bytes_per_interval);
            put(&t, "\n");
        }
        for (uint8_t f = 0; f < st->format_count; f++) {
            const struct uvc_format *fmt = &st->formats[f];
            char name[8];
            uvc_format_name(fmt, name);
            put(&t, "    format %u: %s", fmt->index, name);
            if (fmt->bits_per_pixel)
                put(&t, ", %u bits a pixel", fmt->bits_per_pixel);
            put(&t, ", %u size%s%s\n", fmt->frame_count, fmt->frame_count == 1 ? "" : "s",
                fmt->kind == UVC_KIND_OTHER ? " (not shown by Kovalen)" : "");
            for (uint8_t k = 0; k < fmt->frame_count; k++) {
                const struct uvc_frame *fr = &fmt->frames[k];
                put(&t, "      %u: %ux%u", fr->index, fr->width, fr->height);
                if (fr->max_bytes)
                    put(&t, ", up to %u bytes", fr->max_bytes);
                put(&t, ", fps ");
                if (fr->continuous) {
                    put_fps(&t, fr->intervals[1]);
                    put(&t, "-");
                    put_fps(&t, fr->intervals[0]);
                } else {
                    for (uint8_t i = 0; i < fr->interval_count; i++) {
                        if (i)
                            put(&t, " ");
                        put_fps(&t, fr->intervals[i]);
                    }
                }
                put(&t, "\n");
            }
        }
    }
    if (fn->problems) {
        put(&t, "  problems in its descriptors:%s%s%s%s%s\n",
            (fn->problems & UVC_PROBLEM_TRUNCATED) ? " cut short;" : "",
            (fn->problems & UVC_PROBLEM_TOO_MANY) ? " more than Kovalen keeps (some left out);" : "",
            (fn->problems & UVC_PROBLEM_BAD_FRAME) ? " a size or format that lies;" : "",
            (fn->problems & UVC_PROBLEM_ORPHAN) ? " a size without its format;" : "",
            (fn->problems & UVC_PROBLEM_NO_HEADER) ? " a streaming interface without a header;" : "");
    }
    put_stream_stats(&t, c);
    struct choice one;
    if (__atomic_load_n(&c->single_only, __ATOMIC_ACQUIRE)) {
        char mode[sizeof c->dev.mode];
        if (choose(c->fn, c->speed, true, NULL, &one))
            describe_choice(&one, mode, sizeof mode);
        else
            strlcpy(mode, "nothing fits", sizeof mode);
        put(&t, "  one transaction a service interval only (nothing came on a bigger "
            "setting): Kovalen shows %s\n", mode);
    } else if (c->dev.usable)
        put(&t, "  Kovalen would show: %s\n", c->dev.mode);
    else
        put(&t, "  Kovalen can't show its picture: %s\n", c->dev.mode);
}

static const struct camera_device_ops uvc_ops = {
    .negotiate = negotiate,
    .start = start,
    .stop = stop,
    .shutter = shutter,
    .report = report,
    .get = camera_get,
    .put = camera_put,
};

/* ---------------------------------------------- coming and going -- */

/* Why nothing can be shown, in words (for the report and the verdict). */
static void why_unusable(const struct uvc_function *fn, char *out, size_t size)
{
    bool any_iso = false, any_bulk = false, any_known = false;
    for (uint8_t s = 0; s < fn->stream_count; s++) {
        const struct uvc_stream *st = &fn->streams[s];
        any_bulk |= st->bulk;
        for (uint8_t a = 0; a < st->alt_count; a++)
            any_iso |= (st->alts[a].ep_attributes & 3) == 1;
        for (uint8_t f = 0; f < st->format_count; f++)
            any_known |= st->formats[f].kind != UVC_KIND_OTHER;
    }
    if (fn->stream_count == 0)
        strlcpy(out, "it has no streaming interface", size);
    else if (any_bulk && !any_iso)
        strlcpy(out, "it streams over a bulk endpoint (PLAN.md K693)", size);
    else if (!any_known)
        strlcpy(out, "none of its formats is YUY2, NV12 or Motion JPEG", size);
    else
        strlcpy(out, "no size up to 4096x4096 fits the bus (PLAN.md K692)", size);
}

struct uvc_camera *uvc_attach(struct usbv *v, uint8_t *config, size_t length, uint8_t speed,
                              uint16_t vendor, uint16_t product, uint8_t port)
{
    struct uvc_camera *c = kzalloc(sizeof *c);
    struct uvc_function *fn = kzalloc(sizeof *fn);
    if (c == NULL || fn == NULL) {
        kfree(c);
        kfree(fn);
        klog_warn("Camera %04x:%04x: no memory to keep it", vendor, product);
        return NULL;
    }
    int err = uvc_parse_config(config, length, fn);
    if (err < 0) {
        klog_warn("Camera %04x:%04x: its descriptors can't be read (%s)", vendor, product,
                  error_name(err));
        kfree(c);
        kfree(fn);
        return NULL;
    }
    c->v = v;
    c->config = config;
    c->config_length = length;
    c->fn = fn;
    c->speed = speed;
    c->port = port;
    c->refs = 1;                                /* xhci.c's, until uvc_detach */
    mutex_init(&c->lock, "uvc camera");
    c->dev.ops = &uvc_ops;
    c->dev.driver = c;
    c->dev.vendor = vendor;
    c->dev.product = product;
    c->dev.has_shutter = (fn->camera_controls & UVC_CT_PRIVACY_BIT) && fn->camera_terminal != 0;
    ksnprintf(c->dev.name, sizeof c->dev.name, "USB camera (%04x:%04x)", vendor, product);
    struct choice ch;
    c->dev.usable = choose(fn, speed, false, NULL, &ch);
    if (c->dev.usable)
        describe_choice(&ch, c->dev.mode, sizeof c->dev.mode);
    else
        why_unusable(fn, c->dev.mode, sizeof c->dev.mode);
    klog_ok("USB camera: %04x:%04x on port %u, %s, UVC %x.%02x; %s%s", vendor, product, port,
            speed_text(speed), fn->bcd_uvc >> 8, fn->bcd_uvc & 0xFF,
            c->dev.usable ? "shows " : "can't be shown: ", c->dev.mode);
    camera_register(&c->dev);
    return c;
}

void uvc_detach(struct uvc_camera *c, bool broken)
{
    __atomic_store_n(&c->gone, true, __ATOMIC_RELEASE);
    camera_unregister(&c->dev, broken);
    camera_put(&c->dev);                        /* xhci.c's reference */
}
