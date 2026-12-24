/*
 * selftest.c - `cameraapp --selftest`: everything the Camera app does,
 * without a window and without a camera.
 *
 * A fake camera (fake_*) plays the kernel's part: it refuses until "the
 * person" allows (or says why not: no camera, in use, the switch off,
 * denied, a camera whose formats can't be shown), then hands out
 * pictures from a fake shared buffer - YUY2, NV12 and a Motion JPEG
 * without Huffman tables, as webcams send - and ends the stream the ways
 * the kernel does (-ECANCELED: stopped; -EIO with the GONE flag:
 * unplugged; -EIO: failed). The model is checked word for word; the
 * converter's colours to the value; a picture whose record lies about its
 * size is refused, never read past.
 *
 * Then the window (kui_app_*, headless): an agent can't turn the camera
 * on (KUI_PERSON_ONLY) but can turn it off; the person can do both; the
 * meaning tree names the picture but holds no pixels. And the golden
 * pictures (golden.h): off, on with a picture, light, high contrast,
 * 150%, no camera, denied. Exit code: the failed checks.
 */
#include "cameraapp.h"
#include "golden.h"
#include "gfx/system.h"

static int checks, failures;

#define CHECK(c) do {                                                           \
    checks++;                                                                   \
    if (!(c)) {                                                                 \
        failures++;                                                             \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                     \
    }                                                                           \
} while (0)
#define CHECK_HAS(got, want) do {                                               \
    checks++;                                                                   \
    if (strstr((got), (want)) == NULL) {                                        \
        failures++;                                                             \
        printf("FAIL %s:%d: \"%s\" lacks \"%s\"\n", __FILE__, __LINE__,         \
               (got), (want));                                                  \
    }                                                                           \
} while (0)

/* A Motion JPEG picture of 16x16 (red left half, blue right half) with
 * its Huffman tables taken out, as a camera sends it (the standard ones
 * of JPEG Annex K are meant). */
static const uint8_t mjpeg16[] = { 0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x43, 0x00, 0x03, 0x02, 0x02, 0x03, 0x02, 0x02, 0x03, 0x03, 0x03, 0x03, 0x04, 0x03, 0x03, 0x04, 0x05, 0x08, 0x05, 0x05, 0x04, 0x04, 0x05, 0x0A, 0x07, 0x07, 0x06, 0x08, 0x0C, 0x0A, 0x0C, 0x0C, 0x0B, 0x0A, 0x0B, 0x0B, 0x0D, 0x0E, 0x12, 0x10, 0x0D, 0x0E, 0x11, 0x0E, 0x0B, 0x0B, 0x10, 0x16, 0x10, 0x11, 0x13, 0x14, 0x15, 0x15, 0x15, 0x0C, 0x0F, 0x17, 0x18, 0x16, 0x14, 0x18, 0x12, 0x14, 0x15, 0x14, 0xFF, 0xDB, 0x00, 0x43, 0x01, 0x03, 0x04, 0x04, 0x05, 0x04, 0x05, 0x09, 0x05, 0x05, 0x09, 0x14, 0x0D, 0x0B, 0x0D, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0x14, 0xFF, 0xC0, 0x00, 0x11, 0x08, 0x00, 0x10, 0x00, 0x10, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3F, 0x00, 0xF9, 0xD2, 0xBC, 0x0A, 0xBD, 0xF6, 0xBC, 0x0A, 0xBF, 0x70, 0xFA, 0x32, 0xFF, 0x00, 0xCC, 0xE3, 0xFE, 0xE0, 0x7F, 0xEE, 0x63, 0xFA, 0x37, 0xE9, 0x0D, 0xFF, 0x00, 0x32, 0xAF, 0xFB, 0x8D, 0xFF, 0x00, 0xB8, 0x8F, 0xFF, 0xD9 };

/* ------------------------------------------------------------- the fake -- */

#define FAKE_W      64
#define FAKE_H      48
#define FAKE_SLOT   (FAKE_W * FAKE_H * 2)

static struct fake {
    unsigned access;            /* CAMERA_ACCESS_*                          */
    uint32_t flags;             /* camera_info.flags                        */
    int  open_error;            /* OPEN's error when allowed (0: ok)        */
    int  map_error;
    int  ask_error;
    int  asks, opens, closes, maps, unmaps;
    int  open;                  /* streams open                             */
    int  frame_error;           /* FRAME's answer when no picture is ready  */
    bool ready;                 /* a picture waits                          */
    struct camera_frame next;
    uint32_t stream_flags;
    uint64_t now;
    uint8_t buffer[3 * FAKE_SLOT];
} fake;

static void fake_reset(void)
{
    memset(&fake, 0, sizeof fake);
    fake.access = CAMERA_ACCESS_ALLOWED;
    fake.flags = CAMERA_PRESENT;
    fake.frame_error = -EAGAIN;
    fake.now = 10000;
}

static int fake_info(void *user, struct camera_info *out)
{
    (void)user;
    memset(out, 0, sizeof *out);
    out->flags = fake.flags | (fake.open ? CAMERA_IN_USE : 0);
    out->access = fake.access;
    out->quiet_ms = 25000;
    strlcpy(out->device, "Fake Camera (1234:0005)", sizeof out->device);
    strlcpy(out->subject, "app:cameraapp", sizeof out->subject);
    strlcpy(out->rule, "only the person can allow it", sizeof out->rule);
    if (fake.open_error == -EBUSY)
        strlcpy(out->user, "photobooth", sizeof out->user);
    return 0;
}

static int fake_open(void *user, const struct camera_config *config)
{
    (void)user;
    if (config->formats != CAMERA_FORMATS_KNOWN || config->width || config->flags)
        return -EINVAL;
    if (fake.flags & CAMERA_OFF)
        return -EACCES;
    if (fake.access != CAMERA_ACCESS_ALLOWED)
        return -EACCES;
    if (fake.open_error != 0)
        return fake.open_error;
    fake.opens++;
    fake.open++;
    return 70;
}

static int fake_ask(void *user)
{
    (void)user;
    fake.asks++;
    if (fake.ask_error)
        return fake.ask_error;
    fake.access = CAMERA_ACCESS_ASKING;
    return 0;
}

static const uint8_t *fake_map(void *user, int stream, size_t *bytes, int *error)
{
    (void)user;
    if (stream != 70 || fake.map_error) {
        *error = stream != 70 ? -EBADF : fake.map_error;
        return NULL;
    }
    fake.maps++;
    *bytes = sizeof fake.buffer;
    return fake.buffer;
}

static void fake_unmap(void *user, const uint8_t *at, size_t bytes)
{
    (void)user;
    if (at == fake.buffer && bytes == sizeof fake.buffer)
        fake.unmaps++;
}

static int fake_frame(void *user, int stream, struct camera_frame *out)
{
    (void)user;
    if (stream != 70)
        return -EBADF;
    if (!fake.ready)
        return fake.frame_error;
    fake.ready = false;
    *out = fake.next;
    return 0;
}

static int fake_status(void *user, int stream, struct camera_status *out)
{
    (void)user;
    if (stream != 70)
        return -EBADF;
    memset(out, 0, sizeof *out);
    out->flags = fake.stream_flags ? fake.stream_flags : CAMERA_STREAM_RUNNING;
    out->format = CAMERA_FORMAT_YUY2;
    out->width = 1280;
    out->height = 720;
    out->interval_100ns = 333333;
    out->fps_x100 = 2997;
    strlcpy(out->device, "Fake Camera (1234:0005)", sizeof out->device);
    return 0;
}

static void fake_close(void *user, int stream)
{
    (void)user;
    if (stream == 70 && fake.open > 0) {
        fake.open--;
        fake.closes++;
    }
}

static uint64_t fake_now(void *user)
{
    (void)user;
    return fake.now;
}

static const struct cam_io fake_io = {
    .info = fake_info, .open = fake_open, .ask = fake_ask, .map = fake_map,
    .unmap = fake_unmap, .frame = fake_frame, .status = fake_status, .close = fake_close,
    .now_ms = fake_now,
};

/* A YUY2 picture in slot `slot`: the left half Y=235 (white), the right
 * Y=16 (black), no colour. */
static void give_yuy2(unsigned slot)
{
    uint8_t *p = fake.buffer + slot * FAKE_SLOT;
    for (int y = 0; y < FAKE_H; y++)
        for (int x = 0; x < FAKE_W; x += 2) {
            uint8_t *q = p + (size_t)y * FAKE_W * 2 + (size_t)x * 2;
            q[0] = q[2] = x < FAKE_W / 2 ? 235 : 16;
            q[1] = q[3] = 128;
        }
    fake.next = (struct camera_frame){ .sequence = 1, .slot = slot, .offset = slot * FAKE_SLOT,
                                       .bytes = FAKE_SLOT, .format = CAMERA_FORMAT_YUY2,
                                       .width = FAKE_W, .height = FAKE_H, .stride = FAKE_W * 2 };
    fake.ready = true;
}

static uint32_t rgb_at(const struct gfx_surface *s, int x, int y)
{
    return s->pixels[(size_t)y * (size_t)s->stride + (size_t)x] & 0xFFFFFFu;
}

static bool near(uint32_t got, uint32_t want)
{
    for (int k = 0; k < 24; k += 8) {
        int a = (int)(got >> k & 0xFF), b = (int)(want >> k & 0xFF);
        if (a - b > 24 || b - a > 24)
            return false;
    }
    return true;
}

/* --------------------------------------------------------------- tests -- */

static void test_convert(void)
{
    struct gfx_surface s = { 0 };
    /* YUY2: white and black, and pure colours from U and V. */
    give_yuy2(0);
    CHECK(camapp_convert(&fake.next, fake.buffer, FAKE_SLOT, &s) == 0);
    CHECK(s.width == FAKE_W && s.height == FAKE_H);
    CHECK(rgb_at(&s, 0, 0) == 0xFFFFFF);
    CHECK(rgb_at(&s, FAKE_W - 1, FAKE_H - 1) == 0x000000);
    uint8_t red[4] = { 81, 90, 81, 240 };       /* BT.601 limited-range red */
    struct camera_frame f = { .format = CAMERA_FORMAT_YUY2, .width = 2, .height = 1,
                              .stride = 4, .bytes = 4 };
    CHECK(camapp_convert(&f, red, 4, &s) == 0);
    CHECK(near(rgb_at(&s, 0, 0), 0xFF0000));
    CHECK(near(rgb_at(&s, 1, 0), 0xFF0000));
    /* NV12: a 2x2 picture, its colour plane blue. */
    uint8_t nv[6] = { 41, 41, 41, 41, 240, 110 };
    f = (struct camera_frame){ .format = CAMERA_FORMAT_NV12, .width = 2, .height = 2,
                               .stride = 2, .bytes = 6 };
    CHECK(camapp_convert(&f, nv, 6, &s) == 0);
    CHECK(near(rgb_at(&s, 1, 1), 0x0000FF));
    /* Motion JPEG without Huffman tables: red left, blue right. */
    f = (struct camera_frame){ .format = CAMERA_FORMAT_MJPEG, .bytes = sizeof mjpeg16 };
    CHECK(camapp_convert(&f, mjpeg16, sizeof mjpeg16, &s) == 0);
    CHECK(s.width == 16 && s.height == 16);
    CHECK(near(rgb_at(&s, 2, 8), 0xFF0000));
    CHECK(near(rgb_at(&s, 13, 8), 0x0000FF));
    /* Lies: too short for its rows, a stride under a row, odd NV12,
     * sizes past the limits, an unknown format, a cut JPEG. */
    f = (struct camera_frame){ .format = CAMERA_FORMAT_YUY2, .width = FAKE_W, .height = FAKE_H,
                               .stride = FAKE_W * 2 };
    CHECK(camapp_convert(&f, fake.buffer, FAKE_SLOT - 1, &s) == -EINVAL);
    f.stride = FAKE_W;
    CHECK(camapp_convert(&f, fake.buffer, FAKE_SLOT, &s) == -EINVAL);
    f = (struct camera_frame){ .format = CAMERA_FORMAT_NV12, .width = 3, .height = 2,
                               .stride = 4 };
    CHECK(camapp_convert(&f, nv, 6, &s) == -EINVAL);
    f = (struct camera_frame){ .format = CAMERA_FORMAT_YUY2, .width = CAMERA_WIDTH_MAX + 2,
                               .height = 1, .stride = (CAMERA_WIDTH_MAX + 2) * 2 };
    CHECK(camapp_convert(&f, fake.buffer, sizeof fake.buffer, &s) == -EINVAL);
    f = (struct camera_frame){ .format = 1u << 7, .width = 2, .height = 1, .stride = 4 };
    CHECK(camapp_convert(&f, red, 4, &s) == -EINVAL);
    f = (struct camera_frame){ .format = CAMERA_FORMAT_MJPEG };
    CHECK(camapp_convert(&f, mjpeg16, 40, &s) == -EINVAL);
    /* Fitting keeps the shape. */
    struct gfx_rect r = camapp_fit(1280, 720, gfx_rect_make(0, 0, 800, 800));
    CHECK(r.w == 800 && r.h == 450 && r.y == 175 && r.x == 0);
    r = camapp_fit(640, 480, gfx_rect_make(10, 0, 1000, 300));
    CHECK(r.h == 300 && r.w == 400 && r.x == 310);
    r = camapp_fit(0, 480, gfx_rect_make(0, 0, 100, 100));
    CHECK(r.w == 0);
    if (s.pixels != NULL)
        gfx_surface_free(&s);
}

static void test_on_off(void)
{
    static struct camapp c;
    char text[200];
    fake_reset();
    fake.access = CAMERA_ACCESS_NOT_ASKED;
    camapp_init(&c, &fake_io);
    camapp_status_text(&c, text, sizeof text);
    CHECK_HAS(text, "Off - Fake Camera");
    /* The first time: asked, then allowed - on by itself. */
    CHECK(camapp_on(&c) == 0);
    CHECK(c.state == CAM_ASKING && fake.asks == 1);
    camapp_status_text(&c, text, sizeof text);
    CHECK_HAS(text, "Waiting for your answer");
    camapp_tick(&c);
    CHECK(c.state == CAM_ASKING);
    fake.access = CAMERA_ACCESS_ALLOWED;
    camapp_tick(&c);                            /* not a second yet */
    CHECK(c.state == CAM_ASKING);
    fake.now += CAMAPP_ASK_LOOK_MS;
    camapp_tick(&c);
    CHECK(c.state == CAM_ON && fake.opens == 1 && fake.maps == 1);
    camapp_status_text(&c, text, sizeof text);
    CHECK_HAS(text, "On - Fake Camera (1234:0005) - 1280x720 YUY2, 29.9 fps");
    /* Pictures. */
    camapp_tick(&c);
    CHECK(!c.have_picture);
    give_yuy2(1);
    camapp_tick(&c);
    CHECK(c.have_picture && c.shown == 1);
    CHECK(rgb_at(&c.picture, 0, 0) == 0xFFFFFF);
    /* A record pointing outside the buffer: counted, not read. */
    give_yuy2(2);
    fake.next.offset = sizeof fake.buffer - 10;
    camapp_tick(&c);
    CHECK(c.bad == 1 && c.shown == 1);
    /* Off: closed, unmapped; the picture goes. */
    camapp_off(&c);
    CHECK(c.state == CAM_OFF && fake.open == 0 && fake.unmaps == 1 && !c.have_picture);
    /* Stopped from the indicator: off, said so. */
    CHECK(camapp_on(&c) == 0 && c.state == CAM_ON);
    fake.frame_error = -ECANCELED;
    camapp_tick(&c);
    CHECK(c.state == CAM_OFF && fake.open == 0);
    CHECK_HAS(c.notice, "indicator's Stop");
    CHECK(!c.notice_error);
    /* Unplugged. */
    fake.frame_error = -EAGAIN;
    CHECK(camapp_on(&c) == 0);
    fake.frame_error = -EIO;
    fake.stream_flags = CAMERA_STREAM_GONE;
    camapp_tick(&c);
    CHECK(c.state == CAM_OFF && fake.open == 0);
    CHECK_HAS(c.notice, "unplugged");
    /* Failed. */
    fake.stream_flags = 0;
    fake.frame_error = -EAGAIN;
    CHECK(camapp_on(&c) == 0);
    fake.frame_error = -EIO;
    camapp_tick(&c);
    CHECK_HAS(c.notice, "failed");
    /* The mapping refused: the stream is closed again at once. */
    fake.frame_error = -EAGAIN;
    fake.map_error = -ENOMEM;
    CHECK(camapp_on(&c) == -ENOMEM);
    CHECK(c.state == CAM_OFF && fake.open == 0);
    CHECK_HAS(c.notice, "can't be read");
    fake.map_error = 0;
    camapp_free(&c);
    CHECK(fake.open == 0 && fake.opens == fake.closes);
}

static void test_refusals(void)
{
    static struct camapp c;
    fake_reset();
    camapp_init(&c, &fake_io);
    fake.open_error = -ENODEV;
    CHECK(camapp_on(&c) == -ENODEV);
    CHECK_HAS(c.notice, "No camera was found");
    fake.open_error = -EBUSY;
    CHECK(camapp_on(&c) == -EBUSY);
    CHECK_HAS(c.notice, "in use by photobooth");
    fake.open_error = -ENOSYS;
    CHECK(camapp_on(&c) == -ENOSYS);
    CHECK_HAS(c.notice, "camera report");
    fake.open_error = 0;
    fake.flags |= CAMERA_OFF;
    CHECK(camapp_on(&c) == -EACCES);
    CHECK_HAS(c.notice, "Settings > Privacy & Security > Camera");
    CHECK(fake.asks == 0);                      /* nothing to ask: the switch */
    fake.flags &= ~CAMERA_OFF;
    fake.access = CAMERA_ACCESS_DENIED;
    CHECK(camapp_on(&c) == -EACCES);
    CHECK_HAS(c.notice, "You didn't allow");
    fake.access = CAMERA_ACCESS_QUIET;
    CHECK(camapp_on(&c) == -EACCES);
    CHECK_HAS(c.notice, "25 seconds");
    fake.access = CAMERA_ACCESS_REFUSED;
    CHECK(camapp_on(&c) == -EACCES);
    CHECK_HAS(c.notice, "only the person can allow it");
    fake.access = CAMERA_ACCESS_NOT_ASKED;
    fake.ask_error = -EBUSY;
    CHECK(camapp_on(&c) == -EACCES);
    CHECK_HAS(c.notice, "can't be asked again yet");
    /* Asked, then the person said no / closed it. */
    fake.ask_error = 0;
    CHECK(camapp_on(&c) == 0 && c.state == CAM_ASKING);
    fake.access = CAMERA_ACCESS_DENIED;
    fake.now += CAMAPP_ASK_LOOK_MS;
    camapp_tick(&c);
    CHECK(c.state == CAM_OFF);
    CHECK_HAS(c.notice, "You didn't allow");
    fake.access = CAMERA_ACCESS_NOT_ASKED;
    CHECK(camapp_on(&c) == 0);
    fake.access = CAMERA_ACCESS_QUIET;
    fake.now += CAMAPP_ASK_LOOK_MS;
    camapp_tick(&c);
    CHECK_HAS(c.notice, "closed without an answer");
    CHECK(fake.opens == 0);
    camapp_free(&c);
}

static kui_id toggle_id(void)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));    /* kui's own root */
    id = kui_child_id(id, kui_key("camera"));
    id = kui_child_id(id, kui_key("bar"));
    return kui_child_id(id, kui_key("toggle"));
}

static void step(kui_app *a, uint64_t now)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_tick(a, now);
    kui_app_event(a, &none);
    kui_app_frame(a, CAMAPP_WIDTH, CAMAPP_HEIGHT);
}

static void test_window(void)
{
    static struct camapp c;
    fake_reset();
    camapp_init(&c, &fake_io);
    struct kui_app_def def = { .size = sizeof def, .state = &c, .user = &c,
                               .view = camapp_view, .update = camapp_update,
                               .keys_msg = MSG_KEYS };
    kui_app *a = NULL;
    CHECK(kui_app_create(&def, &a) == 0);
    if (a == NULL) {
        camapp_free(&c);
        return;
    }
    CHECK(kui_app_frame(a, CAMAPP_WIDTH, CAMAPP_HEIGHT) == 0);
    kui_ui *ui = kui_app_ui(a);
    /* An agent can't turn the camera on - neither by the button (person
     * only) nor by a message from elsewhere; the person can. */
    CHECK(kui_act(ui, toggle_id(), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES);
    struct kui_msg m = { .size = sizeof m, .msg = MSG_TOGGLE, .source = KUI_SOURCE_AGENT };
    CHECK(kui_app_deliver(a, &m));
    step(a, 100);
    CHECK(c.state == CAM_OFF && fake.opens == 0);
    CHECK(kui_act(ui, toggle_id(), KUI_ACT_PRESS, KUI_SOURCE_PERSON, 0) == 0);
    step(a, 200);
    CHECK(c.state == CAM_ON && fake.opens == 1);
    /* The timer's ticks alone take pictures; the meaning tree names the
     * picture and its size, never its pixels. */
    give_yuy2(0);
    m = (struct kui_msg){ .size = sizeof m, .msg = MSG_TICK, .source = KUI_SOURCE_AGENT };
    CHECK(kui_app_deliver(a, &m));
    CHECK(c.shown == 0);
    m.source = KUI_SOURCE_PROGRAM;
    CHECK(kui_app_deliver(a, &m));
    CHECK(c.shown == 1);
    step(a, 300);
    static char meaning[16384];
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK_HAS(meaning, "Camera picture, 64x48");
    CHECK_HAS(meaning, "Turn camera off");
    CHECK_HAS(meaning, "On - Fake Camera");
    /* Off is anyone's: an agent may take the camera away. */
    CHECK(kui_act(ui, toggle_id(), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == 0);
    step(a, 400);
    CHECK(c.state == CAM_OFF && fake.open == 0);
    kui_meaning(ui, meaning, sizeof meaning);
    CHECK_HAS(meaning, "No picture: the camera is off");
    CHECK_HAS(meaning, "for=person");           /* Turn camera on: the person's */
    kui_app_destroy(a);
    camapp_free(&c);
}

/* ------------------------------------------------------------ pictures -- */

#define GOLDEN_OFF          0x7b7ab6b57eeeb74full
#define GOLDEN_ON           0xcad2d76a787a7d4aull
#define GOLDEN_ON_LIGHT     0x35e97a6094aa47b1ull
#define GOLDEN_ON_CONTRAST  0xfd06d56d6625bc24ull
#define GOLDEN_ON_150       0x5c11b6c12100b048ull
#define GOLDEN_NO_CAMERA    0xf48a1c7508d7fbe6ull
#define GOLDEN_DENIED       0xa413cddfa0d5f89full

static void picture(const char *name, struct camapp *c, const struct kui_choices *ch,
                    uint64_t expected)
{
    checks++;
    uint32_t scale = ch != NULL ? ch->scale : 100;
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, (int32_t)(CAMAPP_WIDTH * scale / 100),
                          (int32_t)(CAMAPP_HEIGHT * scale / 100)) < 0) {
        printf("FAIL picture %s: no memory\n", name);
        failures++;
        return;
    }
    struct kui_app_def def = { .size = sizeof def, .state = c, .user = c, .view = camapp_view,
                               .update = camapp_update };
    kui_app *a = NULL;
    int err = kui_app_create(&def, &a);
    if (err == 0 && ch != NULL && kui_app_follow(a, ch, kui_system_theme(ch->dark)) < 0)
        err = -EINVAL;
    if (err == 0)
        err = kui_app_frame(a, s.width, s.height);
    if (err == 0)
        kui_paint(kui_app_ui(a), &s, true);
    if (a != NULL)
        kui_app_destroy(a);
    if (err != 0) {
        printf("FAIL picture %s: not drawn (%s)\n", name, error_name(err));
        failures++;
    } else if (golden_check("cameraapp", name, &s, expected) < 0) {
        failures++;
    }
    gfx_surface_free(&s);
}

/* A test card in the fake's first slot, 320x180: colour bars over a grey
 * ramp, so a picture's scaling and colours show in the golden image. */
static void test_card(struct camapp *c)
{
    static uint8_t card[320 * 180 * 2];
    static const uint8_t bars[7][3] = {         /* Y, U, V (BT.601 75% bars) */
        { 180, 128, 128 }, { 162, 44, 142 }, { 131, 156, 44 }, { 112, 72, 58 },
        { 84, 184, 198 }, { 65, 100, 212 }, { 35, 212, 114 },
    };
    for (int y = 0; y < 180; y++)
        for (int x = 0; x < 320; x += 2) {
            uint8_t *q = card + (size_t)y * 640 + (size_t)x * 2;
            if (y < 120) {
                const uint8_t *b = bars[x * 7 / 320];
                q[0] = q[2] = b[0];
                q[1] = b[1];
                q[3] = b[2];
            } else {
                q[0] = q[2] = (uint8_t)(16 + x * 219 / 320);
                q[1] = q[3] = 128;
            }
        }
    struct camera_frame f = { .format = CAMERA_FORMAT_YUY2, .width = 320, .height = 180,
                              .stride = 640, .bytes = sizeof card };
    if (camapp_convert(&f, card, sizeof card, &c->picture) == 0) {
        c->have_picture = true;
        c->picture_version++;
    }
}

static void test_pictures(void)
{
    static struct camapp c;
    fake_reset();
    camapp_init(&c, &fake_io);
    picture("off", &c, NULL, GOLDEN_OFF);
    /* On, as the model would be: the status as the kernel gives it. */
    c.state = CAM_ON;
    (void)fake_status(NULL, 70, &c.status);
    test_card(&c);
    picture("on", &c, NULL, GOLDEN_ON);
    struct kui_choices light = *kui_get_choices(NULL);
    light.dark = false;
    picture("on-light", &c, &light, GOLDEN_ON_LIGHT);
    struct kui_choices contrast = *kui_get_choices(NULL);
    contrast.high_contrast = true;
    picture("on-contrast", &c, &contrast, GOLDEN_ON_CONTRAST);
    struct kui_choices big = *kui_get_choices(NULL);
    big.scale = 150;
    picture("on-150", &c, &big, GOLDEN_ON_150);
    /* Off again, with the notices. */
    c.state = CAM_OFF;
    c.have_picture = false;
    fake.open_error = -ENODEV;
    (void)camapp_on(&c);
    picture("no-camera", &c, NULL, GOLDEN_NO_CAMERA);
    fake.open_error = 0;
    fake.access = CAMERA_ACCESS_DENIED;
    (void)camapp_on(&c);
    picture("denied", &c, NULL, GOLDEN_DENIED);
    camapp_free(&c);
}

int camapp_selftest(void)
{
    test_convert();
    test_on_off();
    test_refusals();
    test_window();
    test_pictures();
    printf("cameraapp selftest: %d checks, %d failed\n", checks, failures);
    return failures > 255 ? 255 : failures;
}
