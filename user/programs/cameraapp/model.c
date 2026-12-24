/*
 * model.c - the Camera app's work without a window: turning the camera on
 * and off, asking the person, taking each new picture, and the words for
 * every refusal (cameraapp.h says what and why). Every call to the camera
 * goes through struct cam_io, so selftest.c runs all of it with a fake.
 */
#include "cameraapp.h"
#include "gfx/system.h"
#include <stdarg.h>

#define STATUS_LOOK_MS  1000

void camapp_notice(struct camapp *c, bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(c->notice, sizeof c->notice, format, args);
    va_end(args);
    c->notice_error = error;
}

void camapp_init(struct camapp *c, const struct cam_io *io)
{
    memset(c, 0, sizeof *c);
    c->io = *io;
    c->stream = -1;
    struct camera_info info;
    if (c->io.info(c->io.user, &info) == 0) {
        info.device[sizeof info.device - 1] = '\0';
        strlcpy(c->device, info.device, sizeof c->device);
    }
}

static void close_stream(struct camapp *c)
{
    if (c->buffer != NULL)
        c->io.unmap(c->io.user, c->buffer, c->buffer_bytes);
    c->buffer = NULL;
    c->buffer_bytes = 0;
    if (c->stream >= 0)
        c->io.close(c->io.user, c->stream);     /* the camera and its light go off */
    c->stream = -1;
}

void camapp_off(struct camapp *c)
{
    close_stream(c);
    c->state = CAM_OFF;
    c->have_picture = false;
    c->picture_version++;
    memset(&c->status, 0, sizeof c->status);
}

void camapp_free(struct camapp *c)
{
    camapp_off(c);
    if (c->picture.pixels != NULL)
        gfx_surface_free(&c->picture);
    memset(&c->picture, 0, sizeof c->picture);
}

/* Why the kernel said no to OPEN, in the person's words; asks when it
 * may. Returns 0 when a question is now waiting (CAM_ASKING). */
static int refused(struct camapp *c, int err)
{
    struct camera_info info;
    int got = c->io.info(c->io.user, &info);
    if (got == 0) {
        info.rule[sizeof info.rule - 1] = '\0';
        info.user[sizeof info.user - 1] = '\0';
    }
    switch (err) {
    case -ENODEV:
        camapp_notice(c, true, "No camera was found. On a laptop with a camera switch (the "
                      "Legion's is on its right side), check it is on; a camera behind a USB "
                      "hub isn't read yet.");
        return err;
    case -EBUSY:
        camapp_notice(c, true, "The camera is in use by %s. One app at a time can use it.",
                      got == 0 && info.user[0] ? info.user : "another app");
        return err;
    case -ENOSYS:
        camapp_notice(c, true, "This camera sends its picture in a way Kovalen can't show "
                      "yet. `sudo camera report` says what it offers.");
        return err;
    case -EIO:
        camapp_notice(c, true, "The camera didn't start: it failed or was unplugged. Plug it "
                      "in again (or restart), then try again.");
        return err;
    case -EACCES:
        break;
    default:
        camapp_notice(c, true, "The camera couldn't be turned on: %s.", error_name(err));
        return err;
    }
    if (got != 0) {
        camapp_notice(c, true, "The camera isn't allowed for this app.");
        return err;
    }
    if ((info.flags & CAMERA_OFF) && (info.flags & CAMERA_SWITCH_UNREAD)) {
        camapp_notice(c, true, "The camera switch can't be read yet, so the camera stays "
                      "off. Try again in a little while.");
        return err;
    }
    if (info.flags & CAMERA_OFF) {
        camapp_notice(c, true, "The camera is turned off for every app. Turn it on in "
                      "Settings > Privacy & Security > Camera.");
        return err;
    }
    if (info.access == CAMERA_ACCESS_NOT_ASKED || info.access == CAMERA_ACCESS_ASKING) {
        int asked = c->io.ask(c->io.user);
        if (asked == 0 || asked == -EALREADY) {
            c->state = CAM_ASKING;
            c->ask_next_ms = c->io.now_ms(c->io.user) + CAMAPP_ASK_LOOK_MS;
            c->notice[0] = '\0';
            return 0;
        }
        if (asked == -EAGAIN || asked == -EBUSY) {
            camapp_notice(c, true, "The camera's question can't be asked again yet. Try again "
                          "in a little while.");
            return err;
        }
        camapp_notice(c, true, "The camera's question couldn't be asked: %s.",
                      error_name(asked));
        return err;
    }
    if (info.access == CAMERA_ACCESS_DENIED) {
        camapp_notice(c, true, "You didn't allow the Camera app to use the camera. Change it "
                      "in Settings > Privacy & Security > Camera (Forget, then try again).");
        return err;
    }
    if (info.access == CAMERA_ACCESS_QUIET) {
        camapp_notice(c, true, "The question went unanswered; it can be asked again in %u "
                      "seconds.", (info.quiet_ms + 999) / 1000);
        return err;
    }
    camapp_notice(c, true, "The camera isn't allowed: %s.",
                  info.rule[0] ? info.rule : "no rule given");
    return err;
}

int camapp_on(struct camapp *c)
{
    if (c->state == CAM_ON || c->state == CAM_ASKING)
        return 0;
    c->notice[0] = '\0';
    /* The driver's choice of size (up to 1280x720, 15 fps or more), any
     * format we can show (all three). */
    struct camera_config config = { .formats = CAMERA_FORMATS_KNOWN };
    int h = c->io.open(c->io.user, &config);
    if (h < 0)
        return refused(c, h);
    c->stream = h;
    int err = 0;
    c->buffer = c->io.map(c->io.user, h, &c->buffer_bytes, &err);
    if (c->buffer == NULL) {
        close_stream(c);
        camapp_notice(c, true, "The camera's pictures can't be read: %s.",
                      error_name(err ? err : -ENOMEM));
        return err ? err : -ENOMEM;
    }
    err = c->io.status(c->io.user, h, &c->status);
    if (err < 0) {
        close_stream(c);
        camapp_notice(c, true, "The camera can't be read: %s.", error_name(err));
        return err;
    }
    c->status.device[sizeof c->status.device - 1] = '\0';
    if (c->status.device[0])
        strlcpy(c->device, c->status.device, sizeof c->device);
    c->state = CAM_ON;
    c->shown = 0;
    c->bad = 0;
    c->have_picture = false;
    c->picture_version++;
    c->status_next_ms = c->io.now_ms(c->io.user) + STATUS_LOOK_MS;
    return 0;
}

/* The stream ended without us: the kernel's reason, in words. */
static void ended(struct camapp *c, int err)
{
    struct camera_status st;
    bool known = c->io.status(c->io.user, c->stream, &st) == 0;
    camapp_off(c);
    if (err == -ECANCELED)
        camapp_notice(c, false, "The camera was turned off: from the indicator's Stop, in "
                      "Settings, or its permission was taken back.");
    else if (known && (st.flags & CAMERA_STREAM_GONE))
        camapp_notice(c, true, "The camera was unplugged (or its switch turned off).");
    else if (err == -EIO)
        camapp_notice(c, true, "The camera failed and was turned off. Plug it in again (or "
                      "restart), then try again.");
    else
        camapp_notice(c, true, "The camera stopped: %s.", error_name(err));
}

static void take_picture(struct camapp *c)
{
    struct camera_frame f;
    int err = c->io.frame(c->io.user, c->stream, &f);
    if (err == -EAGAIN || err == -ETIMEDOUT || err == -EINTR)
        return;
    if (err < 0) {
        ended(c, err);
        return;
    }
    /* The kernel's numbers, checked against the mapping all the same. */
    if ((uint64_t)f.offset + f.bytes > c->buffer_bytes || f.bytes == 0) {
        c->bad++;
        return;
    }
    int r = camapp_convert(&f, c->buffer + f.offset, f.bytes, &c->picture);
    if (r < 0) {
        c->bad++;                       /* a damaged JPEG: the next one comes */
        return;
    }
    c->have_picture = true;
    c->shown++;
    c->picture_version++;
}

void camapp_tick(struct camapp *c)
{
    uint64_t now = c->io.now_ms(c->io.user);
    if (c->state == CAM_ASKING) {
        if (now < c->ask_next_ms)
            return;
        c->ask_next_ms = now + CAMAPP_ASK_LOOK_MS;
        struct camera_info info;
        if (c->io.info(c->io.user, &info) < 0)
            return;
        if (info.access == CAMERA_ACCESS_ASKING)
            return;                             /* still waiting for the person */
        c->state = CAM_OFF;
        if (info.access == CAMERA_ACCESS_ALLOWED) {
            (void)camapp_on(c);
        } else if (info.access == CAMERA_ACCESS_DENIED) {
            camapp_notice(c, true, "You didn't allow the Camera app to use the camera. Change "
                          "it in Settings > Privacy & Security > Camera.");
        } else {
            camapp_notice(c, false, "The question was closed without an answer. Press Turn "
                          "camera on to be asked again later.");
        }
        return;
    }
    if (c->state != CAM_ON)
        return;
    take_picture(c);
    if (c->state == CAM_ON && now >= c->status_next_ms) {
        c->status_next_ms = now + STATUS_LOOK_MS;
        struct camera_status st;
        if (c->io.status(c->io.user, c->stream, &st) == 0) {
            st.device[sizeof st.device - 1] = '\0';
            c->status = st;
        }
    }
}

static const char *format_name(uint32_t format)
{
    switch (format) {
    case CAMERA_FORMAT_YUY2:  return "YUY2";
    case CAMERA_FORMAT_NV12:  return "NV12";
    case CAMERA_FORMAT_MJPEG: return "Motion JPEG";
    default:                  return "unknown";
    }
}

void camapp_status_text(const struct camapp *c, char *out, size_t size)
{
    const char *device = c->device[0] ? c->device : "Camera";
    switch (c->state) {
    case CAM_ASKING:
        snprintf(out, size, "Waiting for your answer: may the Camera app use the camera?");
        return;
    case CAM_OFF:
        snprintf(out, size, "Off%s%s", c->device[0] ? " - " : "", c->device);
        return;
    case CAM_ON:
        break;
    }
    const struct camera_status *s = &c->status;
    if (s->width == 0) {
        snprintf(out, size, "On - %s", device);
        return;
    }
    /* The measured speed when there is one, else the agreed one. */
    uint32_t fps100 = s->fps_x100;
    if (fps100 == 0 && s->interval_100ns > 0)
        fps100 = (uint32_t)(1000000000ull / s->interval_100ns);
    snprintf(out, size, "On - %s - %ux%u %s, %u.%u fps", device, s->width, s->height,
             format_name(s->format), fps100 / 100, fps100 % 100 / 10);
}

/* ------------------------------------------------------- the real camera -- */

static int real_info(void *user, struct camera_info *out)
{
    (void)user;
    return camera_info(out);
}

static int real_open(void *user, const struct camera_config *config)
{
    (void)user;
    return camera_open(config);
}

static int real_ask(void *user)
{
    (void)user;
    return camera_ask();
}

static const uint8_t *real_map(void *user, int stream, size_t *bytes, int *error)
{
    (void)user;
    int shm = camera_buffer(stream);
    if (shm < 0) {
        *error = shm;
        return NULL;
    }
    long size = shm_size(shm);
    void *at = size > 0 ? shm_map(shm, MAP_READ, error) : NULL;
    if (size <= 0)
        *error = size < 0 ? (int)size : -EINVAL;
    handle_close(shm);                  /* the mapping keeps the memory */
    if (at == NULL)
        return NULL;
    *bytes = (size_t)size;
    return at;
}

static void real_unmap(void *user, const uint8_t *at, size_t bytes)
{
    (void)user;
    (void)bytes;
    (void)memory_unmap((void *)(uintptr_t)at);
}

static int real_frame(void *user, int stream, struct camera_frame *out)
{
    (void)user;
    return camera_frame(stream, out, 0);
}

static int real_status(void *user, int stream, struct camera_status *out)
{
    (void)user;
    return camera_status(stream, out);
}

static void real_close(void *user, int stream)
{
    (void)user;
    handle_close(stream);
}

static uint64_t real_now_ms(void *user)
{
    (void)user;
    return uptime_ms();
}

const struct cam_io camapp_real_io = {
    .info = real_info, .open = real_open, .ask = real_ask, .map = real_map,
    .unmap = real_unmap, .frame = real_frame, .status = real_status, .close = real_close,
    .now_ms = real_now_ms,
};
