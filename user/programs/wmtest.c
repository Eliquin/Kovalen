/*
 * wmtest - tests the desktop (window manager) from the outside, the way
 * real programs use it - and the way broken or hostile ones might.
 *
 *   wmtest          the normal test: protocol checks, then a window that
 *                   waits for a key (the kernel test presses it)
 *   wmtest raw      (started by wmtest) speaks the protocol by hand and
 *                   breaks every rule it can
 *   wmtest gone     opens a window and waits for WM_EVENT_GONE (the
 *                   kernel test kills the desktop meanwhile)
 *
 * The kernel test (proc_test.c) starts `desktop`, then `wmtest`; once
 * the file /tmp/wmtest.ready exists it presses W until wmtest exits.
 *
 * Exit code 0 = everything passed. Each failure prints what was wrong.
 */
#include "learnos.h"
#include "wm/protocol.h"
#include "wm/wm.h"
#include "gfx/gfx.h"

#define READY_FILE   "/tmp/wmtest.ready"
#define ANSWER_MS    3000       /* the desktop answers within this     */
#define SILENCE_MS   300        /* "no answer" = nothing within this   */

static int failures;

#define CHECK(cond) do {                                                    \
        if (!(cond)) {                                                      \
            printf("wmtest: FAILED line %d: %s\n", __LINE__, #cond);        \
            failures++;                                                     \
        }                                                                   \
    } while (0)

/* --------------------------------------------------------- raw mode -- */

static int server = -1, events = -1;
static int64_t desktop_pid;

/* Wait for a message from the desktop; its size, 0 on timeout. */
static long receive(void *data, struct port_message_info *info, uint64_t timeout_ms)
{
    long n = port_receive(events, data, PORT_MESSAGE_MAX, info, timeout_ms);
    if (n == -ETIMEDOUT || n == -EAGAIN)
        return 0;
    return n;
}

/* Wait for a message of type `type` (others are skipped, their handles
 * closed). Returns its size, or 0 if none came in time. */
static long expect(uint32_t type, void *data, struct port_message_info *info, uint64_t ms)
{
    uint64_t deadline = uptime_ms() + ms;
    for (;;) {
        uint64_t now = uptime_ms();
        if (now >= deadline)
            return 0;
        long n = receive(data, info, deadline - now);
        if (n <= 0)
            return n;
        const struct wm_header *h = data;
        if ((size_t)n >= sizeof *h && h->type == type)
            return n;
        if (info->handle >= 0)
            handle_close(info->handle);
    }
}

static void send(const void *data, size_t size)
{
    int err = port_send(server, data, size, NO_HANDLE, 0);
    CHECK(err == 0);
}

/* WM_CREATE; returns the window id (> 0), or the error (< 0). The
 * buffer is mapped and checked, then unmapped. */
static int64_t create(int32_t w, int32_t h, uint32_t flags, uint32_t request)
{
    struct wm_create c;
    memset(&c, 0, sizeof c);
    c.header.type = WM_CREATE;
    c.request = request;
    c.width = w;
    c.height = h;
    c.flags = flags;
    strlcpy(c.title, "raw window", sizeof c.title);
    send(&c, sizeof c);
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    uint64_t deadline = uptime_ms() + ANSWER_MS;
    while (uptime_ms() < deadline) {
        long n = receive(data, &info, deadline - uptime_ms());
        if (n <= 0)
            break;
        const struct wm_header *hd = (const struct wm_header *)data;
        if (hd->type == WM_EV_CREATED && n == sizeof(struct wm_ev_created)) {
            const struct wm_ev_created *m = (const void *)data;
            CHECK(m->request == request);
            CHECK(info.sender_pid == desktop_pid);
            CHECK(info.handle >= 0);
            CHECK(m->width == w && m->height == h && m->stride >= (uint32_t)w);
            int err = 0;
            uint32_t *pixels = shm_map(info.handle, RIGHT_READ | RIGHT_WRITE, &err);
            CHECK(pixels != NULL);
            if (pixels != NULL) {
                /* We can write all of it, last pixel included. */
                pixels[0] = 0xFF112233;
                pixels[(size_t)(h - 1) * m->stride + (size_t)(w - 1)] = 0xFF445566;
                memory_unmap(pixels);
            }
            handle_close(info.handle);
            return hd->window;
        }
        if (hd->type == WM_EV_FAILED && n == sizeof(struct wm_ev_failed)) {
            const struct wm_ev_failed *m = (const void *)data;
            CHECK(m->request == request);
            CHECK(info.handle < 0);
            return m->error;
        }
        if (info.handle >= 0)
            handle_close(info.handle);
    }
    return -ETIMEDOUT;
}

static int raw_mode(void)
{
    server = port_lookup(WM_PORT_NAME);
    events = port_create();
    CHECK(server >= 0 && events >= 0);
    if (server < 0 || events < 0)
        return 1;
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;

    /* 1. Anything before hello is ignored (we're nobody yet). */
    struct wm_header destroy = { WM_DESTROY, 1 };
    send(&destroy, sizeof destroy);

    /* 2. Hello with the wrong version, or without a port: no answer. */
    struct wm_hello hello = { { WM_HELLO, 0 }, WM_PROTOCOL_VERSION + 7, 0 };
    CHECK(port_send(server, &hello, sizeof hello, events, RIGHT_SEND) == 0);
    hello.version = WM_PROTOCOL_VERSION;
    send(&hello, sizeof hello);
    CHECK(expect(WM_EV_WELCOME, data, &info, SILENCE_MS) == 0);

    /* 3. A proper hello: welcome, from the desktop, with the screen. */
    CHECK(port_send(server, &hello, sizeof hello, events, RIGHT_SEND) == 0);
    long n = expect(WM_EV_WELCOME, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_welcome));
    if (n != sizeof(struct wm_ev_welcome))
        return 1;
    const struct wm_ev_welcome *welcome = (const void *)data;
    desktop_pid = info.sender_pid;
    CHECK(welcome->version == WM_PROTOCOL_VERSION);
    CHECK(welcome->screen_width > 0 && welcome->screen_height > 0);
    CHECK(welcome->work_height > 0 && welcome->work_height < welcome->screen_height);

    /* 4. A second hello is refused (one connection per program). */
    int extra = port_create();
    CHECK(port_send(server, &hello, sizeof hello, extra, RIGHT_SEND) == 0);
    CHECK(port_receive(extra, data, sizeof data, &info, SILENCE_MS) < 0);
    handle_close(extra);

    /* 5. Bad windows: too small, too big, unknown flags. */
    CHECK(create(10, 100, 0, 1) == -EINVAL);
    CHECK(create(100, WM_WINDOW_MAX_SIDE + 1, 0, 2) == -EINVAL);
    CHECK(create(-5, -5, 0, 3) == -EINVAL);
    CHECK(create(100, 100, 0x80, 4) == -EINVAL);

    /* 6. Up to WM_WINDOWS_PER_PROGRAM windows, then -EMFILE. */
    int64_t ids[WM_WINDOWS_PER_PROGRAM];
    for (int i = 0; i < WM_WINDOWS_PER_PROGRAM; i++) {
        ids[i] = create(120 + i, 90 + i, i % 2 ? WM_FLAG_RESIZABLE : 0, 10 + (uint32_t)i);
        CHECK(ids[i] > 0);
    }
    CHECK(create(100, 100, 0, 30) == -EMFILE);

    /* 7. Garbage: wrong sizes, impossible counts, other windows, unknown
     * types, a handle where none belongs. None of it may hurt. */
    struct wm_present present;
    memset(&present, 0, sizeof present);
    present.header.type = WM_PRESENT;
    present.header.window = (uint32_t)ids[0];
    present.count = 1000;
    send(&present, sizeof present);
    present.count = 2;
    send(&present, sizeof present.header + 8);              /* cut off */
    present.header.window = 0x7FFFFFF0;                     /* not ours */
    present.count = 0;
    send(&present, sizeof present);
    struct wm_header nonsense = { 0xDEADBEEF, (uint32_t)ids[1] };
    send(&nonsense, sizeof nonsense);
    uint8_t noise[PORT_MESSAGE_MAX];
    for (size_t i = 0; i < sizeof noise; i++)
        noise[i] = (uint8_t)(i * 37 + 11);
    for (uint32_t type = 0; type < 8; type++) {
        memcpy(noise, &type, sizeof type);
        send(noise, sizeof noise);
        send(noise, 3);
    }
    int stray = shm_create(4096);
    CHECK(port_send(server, &destroy, sizeof destroy, stray, RIGHT_READ) == 0);
    handle_close(stray);
    struct wm_set_title title;
    memset(&title, 'x', sizeof title);                      /* no '\0' at all */
    title.header.type = WM_SET_TITLE;
    title.header.window = (uint32_t)ids[2];
    send(&title, sizeof title);

    /* 8. A real present: the desktop acknowledges it. */
    struct wm_present ok;
    memset(&ok, 0, sizeof ok);
    ok.header.type = WM_PRESENT;
    ok.header.window = (uint32_t)ids[3];
    ok.serial = 1;
    ok.count = 1;
    ok.rects[0] = (struct wm_rect){ -50, -50, 100000, 100000 };    /* clipped */
    send(&ok, sizeof ok - sizeof ok.rects + sizeof ok.rects[0]);
    n = expect(WM_EV_PRESENTED, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_presented));
    if (n == sizeof(struct wm_ev_presented))
        CHECK(((const struct wm_ev_presented *)data)->header.window == (uint32_t)ids[3]);

    /* 9. Closing one makes room for another; the desktop still works. */
    struct wm_header close_one = { WM_DESTROY, (uint32_t)ids[0] };
    send(&close_one, sizeof close_one);
    CHECK(create(150, 100, 0, 40) > 0);
    CHECK(create(150, 100, 0, 41) == -EMFILE);

    /* Leaving without closing anything: the desktop must notice (our
     * port hangs up) and remove all our windows by itself. */
    return failures == 0 ? 0 : 1;
}

/* ------------------------------------------------------ library mode -- */

static void mark_ready(void)
{
    int f = file_open(READY_FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(f >= 0);
    if (f >= 0)
        handle_close(f);
}

/* Wait for an event of `type` (others are skipped). */
static bool wait_for(enum wm_event_type type, struct wm_event *e, uint64_t ms)
{
    uint64_t deadline = uptime_ms() + ms;
    while (uptime_ms() < deadline) {
        int r = wm_wait_event(e, deadline - uptime_ms());
        if (r < 0)
            return false;
        if (r == 1 && e->type == type)
            return true;
        if (r == 1 && e->type == WM_EVENT_GONE)
            return false;
    }
    return false;
}

static struct wm_window *open_window(void)
{
    int err = 0;
    struct wm_window *w = wm_window_open("wmtest", 200, 150, WM_FLAG_RESIZABLE, "app", &err);
    CHECK(w != NULL);
    if (w == NULL) {
        printf("wmtest: can't open a window: %s\n", error_name(err));
        return NULL;
    }
    CHECK(!wm_standalone());
    struct gfx_surface *s = wm_window_surface(w);
    CHECK(s != NULL && s->width == 200 && s->height == 150);
    int32_t sw = 0, sh = 0, work = 0;
    wm_screen_size(&sw, &sh, &work);
    CHECK(sw > 0 && sh > 0 && work > 0 && work < sh);
    gfx_clear(s, gfx_rgb(0x20, 0x80, 0x40));
    CHECK(wm_window_present(w, NULL, 0) == 0);
    struct gfx_rect part = gfx_rect_make(10, 10, 20, 20);
    CHECK(wm_window_present(w, &part, 1) == 0);
    CHECK(wm_window_set_title(w, "wmtest - waiting for W") == 0);
    return w;
}

static int normal_mode(void)
{
    /* The desktop may still be starting: wait for its port. */
    int port = -1;
    for (int i = 0; i < 200 && (port = port_lookup(WM_PORT_NAME)) < 0; i++)
        sleep_ms(50);
    CHECK(port >= 0);
    if (port < 0)
        return 1;
    handle_close(port);

    /* The rule-breaker runs first, in its own process. */
    const char *argv[] = { "wmtest", "raw" };
    int64_t child = spawn("wmtest", argv, 2);
    CHECK(child > 0);
    int code = -1;
    if (child > 0)
        CHECK(wait_child(child, &code) == child && code == 0);

    struct wm_window *w = open_window();
    if (w == NULL)
        return 1;
    struct wm_event e;
    /* A new window is the active one. */
    CHECK(wait_for(WM_EVENT_FOCUS, &e, ANSWER_MS) && e.on && e.window == w);
    mark_ready();
    /* The kernel test presses W: it reaches our window, with its letter. */
    bool got = false;
    uint64_t deadline = uptime_ms() + 20000;
    while (!got && uptime_ms() < deadline)
        if (wait_for(WM_EVENT_KEY, &e, deadline - uptime_ms()) && e.window == w &&
            e.input.key == KEY_W && e.input.action == KEY_ACTION_PRESS)
            got = e.input.codepoint == 'w' || e.input.codepoint == 'W';
    CHECK(got);
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

static int gone_mode(void)
{
    struct wm_window *w = open_window();
    if (w == NULL)
        return 1;
    mark_ready();
    struct wm_event e;
    bool gone = false;
    uint64_t deadline = uptime_ms() + 20000;
    while (!gone && uptime_ms() < deadline) {
        int r = wm_wait_event(&e, deadline - uptime_ms());
        if (r < 0)
            break;
        gone = r == 1 && e.type == WM_EVENT_GONE;
    }
    CHECK(gone);
    /* After GONE, everything fails cleanly instead of crashing. */
    CHECK(wm_window_present(w, NULL, 0) < 0);
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r;
    if (argc == 2 && strcmp(argv[1], "raw") == 0)
        r = raw_mode();
    else if (argc == 2 && strcmp(argv[1], "gone") == 0)
        r = gone_mode();
    else if (argc == 1)
        r = normal_mode();
    else {
        printf("usage: wmtest [raw | gone]   (run by the kernel tests, with the desktop)\n");
        return 2;
    }
    printf("wmtest%s%s: %s\n", argc == 2 ? " " : "", argc == 2 ? argv[1] : "",
           r == 0 ? "passed" : "FAILED");
    return r;
}
