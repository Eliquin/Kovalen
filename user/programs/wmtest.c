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
 *   wmtest frames   frame pacing: callbacks once per frame at the period,
 *                   none while hidden, a fast program paced, a stalled one
 *                   (wmtest stall) holding nobody up, a one-window change
 *                   repainting only its rectangle, no memory growth
 *   wmtest list     the window list: contents, change events, actions on
 *                   our own windows and on another program's (wmtest victim)
 *   wmtest perm-target / perm-other   the permission rule: perm-other runs
 *                   as another user (the kernel test starts it so) and may
 *                   neither see nor touch perm-target's window
 *
 * The kernel test (proc_test.c) starts `desktop`, then `wmtest`; once
 * the file /tmp/wmtest.ready exists it presses W until wmtest exits.
 * frames_test.c starts its own desktop for frames, list and the two perm
 * modes.
 *
 * Exit code 0 = everything passed. Each failure prints what was wrong.
 */
#include "kovalen.h"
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
    for (uint32_t type = 0; type < 20; type++) {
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

    /* 8b. Presents sent as fast as possible are acknowledged once per
     * frame the desktop composes, not once each (FRAME PACING): 30 sent
     * within a millisecond or two are a handful of acknowledgements. */
    for (int i = 0; i < 30; i++)
        send(&ok, sizeof ok - sizeof ok.rects + sizeof ok.rects[0]);
    int acks = 0;
    while (expect(WM_EV_PRESENTED, data, &info, SILENCE_MS) > 0)
        acks++;
    printf("wmtest raw: 30 presents at once -> %d acknowledgements\n", acks);
    CHECK(acks >= 1 && acks <= 6);

    /* 8c. A frame callback for a window that isn't ours: nothing. For
     * ours: exactly one, however often asked. */
    struct wm_header frame = { WM_FRAME, 0x7FFFFFF0 };
    send(&frame, sizeof frame);
    CHECK(expect(WM_EV_FRAME, data, &info, SILENCE_MS) == 0);
    frame.window = (uint32_t)ids[3];
    send(&frame, sizeof frame);
    send(&frame, sizeof frame);
    send(&frame, sizeof frame);
    n = expect(WM_EV_FRAME, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_frame));
    CHECK(expect(WM_EV_FRAME, data, &info, SILENCE_MS) == 0);

    /* 8d. The window list in pages, WM_LIST_PAGE at a time: the windows
     * on screen (ours that have shown a picture, and any others). */
    struct wm_list_windows ask = { { WM_LIST_WINDOWS, 0 }, 77, 0 };
    send(&ask, sizeof ask);
    n = expect(WM_EV_WINDOW_LIST_END, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_window_list_end));
    if (n == sizeof(struct wm_ev_window_list_end)) {
        const struct wm_ev_window_list_end *end = (const void *)data;
        printf("wmtest raw: the window list's first page has %u windows\n", end->count);
        CHECK(end->request == 77 && end->count >= 1 && end->count <= WM_LIST_PAGE);
    }
    /* An action with a cut-off message, or no hello's worth of size: ignored. */
    struct wm_window_action act = { { WM_WINDOW_ACTION, (uint32_t)ids[3] }, WM_ACTION_CLOSE, 5 };
    send(&act, sizeof act - 4);
    CHECK(expect(WM_EV_ACTION_DONE, data, &info, SILENCE_MS) == 0);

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

/* ------------------------------------------------------ frame pacing -- */

#define TARGET_FILE  "/tmp/wmtest.target"
#define DONE_FILE    "/tmp/wmtest.done"

/* A window of our own for the frame and list tests. */
static struct wm_window *plain_window(const char *title, int32_t w, int32_t h)
{
    int err = 0;
    struct wm_window *win = wm_window_open(title, w, h, WM_FLAG_RESIZABLE, "app", &err);
    CHECK(win != NULL);
    if (win == NULL) {
        printf("wmtest: can't open a window: %s\n", error_name(err));
        return NULL;
    }
    gfx_clear(wm_window_surface(win), gfx_rgb(0x30, 0x60, 0x90));
    CHECK(wm_window_present(win, NULL, 0) == 0);
    return win;
}

/* Wait for the next frame callback of `w` (other events are dropped);
 * false if none came within ms. */
static bool next_frame(struct wm_window *w, struct wm_frame_info *out, uint64_t ms)
{
    struct wm_event e;
    uint64_t deadline = uptime_ms() + ms;
    while (uptime_ms() < deadline) {
        int r = wm_wait_event(&e, deadline - uptime_ms());
        if (r < 0)
            return false;
        if (r == 1 && e.type == WM_EVENT_FRAME && e.window == w) {
            *out = e.frame;
            return true;
        }
    }
    return false;
}

/* Draw a small square somewhere new: the "animation". */
static void draw_step(struct wm_window *w, uint32_t step)
{
    struct gfx_surface *s = wm_window_surface(w);
    struct gfx_rect r = gfx_rect_make((int32_t)(step * 7 % (uint32_t)(s->width - 20)), 10, 20, 20);
    gfx_fill_rect(s, r, gfx_rgb((uint8_t)(step * 40), 0x80, 0x40));
    wm_window_present(w, &r, 1);
}

/* This process's (or another's) private memory, from the kernel. */
static uint64_t memory_of(int64_t pid)
{
    struct process_details d;
    return process_details(pid, &d) == 0 ? d.private_bytes : 0;
}

static int64_t desktop_pid_of(void)
{
    static struct process_entry list[PROCESS_LIST_MAX];
    long n = process_list(list, PROCESS_LIST_MAX);
    for (long i = 0; i < n; i++)
        if (strcmp(list[i].name, "desktop") == 0 && list[i].state == PROCESS_ENTRY_RUNNING)
            return list[i].pid;
    return 0;
}

static int frames_mode(void)
{
    struct wm_window *w = plain_window("wmtest frames", 240, 160);
    if (w == NULL)
        return 1;
    uint64_t period = wm_frame_period_ns();
    printf("wmtest frames: the screen refreshes every %lu us\n", (unsigned long)(period / 1000));
    CHECK(period >= 2000000 && period <= 50000000);

    /* 1. Callbacks: one per frame, numbers and times growing, at about
     *    the period. Robust to a busy machine: the median interval is
     *    checked, and only that it is never FASTER than the screen. */
    CHECK(wm_window_animate(w, true) == 0);
    enum { FRAMES = 40 };
    uint64_t times[FRAMES], numbers[FRAMES];
    int got = 0;
    struct wm_frame_info f;
    while (got < FRAMES && next_frame(w, &f, 2000)) {
        times[got] = f.time_ns;
        numbers[got] = f.frame;
        CHECK(f.period_ns == period);
        CHECK(f.next_ns > f.time_ns && f.next_ns - f.time_ns <= 2 * period);
        draw_step(w, (uint32_t)got);
        got++;
    }
    CHECK(got == FRAMES);
    uint64_t intervals[FRAMES];
    int n = 0;
    for (int i = 1; i < got; i++) {
        CHECK(numbers[i] > numbers[i - 1]);
        CHECK(times[i] > times[i - 1]);
        intervals[n++] = times[i] - times[i - 1];
    }
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && intervals[j - 1] > intervals[j]; j--) {
            uint64_t t = intervals[j];
            intervals[j] = intervals[j - 1];
            intervals[j - 1] = t;
        }
    if (n > 0) {
        uint64_t median = intervals[n / 2];
        printf("wmtest frames: median interval %lu us\n", (unsigned long)(median / 1000));
        CHECK(median >= period * 8 / 10 && median <= period * 4);
    }
    /* Never faster than the screen: at most one callback per refresh
     * slot. (Two can come close together - a late frame at the end of
     * one slot, the next on time at the start of the following one - so
     * the span is checked, not the shortest interval.) */
    if (got == FRAMES)
        CHECK(times[got - 1] - times[0] >= (uint64_t)(got - 3) * period);

    /* 2. A fast program is paced: presenting as fast as it can for half
     *    a second makes the desktop compose at most once per refresh. */
    struct wm_ev_stats a, b;
    CHECK(wm_window_animate(w, false) == 0);
    CHECK(wm_desktop_stats(&a) == 0);
    uint64_t start = uptime_ms();
    uint32_t presents = 0;
    while (uptime_ms() - start < 500) {
        draw_step(w, presents++);
        struct wm_event e;
        wm_wait_event(&e, 0);
    }
    CHECK(wm_desktop_stats(&b) == 0);
    uint64_t elapsed_ns = (uptime_ms() - start) * 1000000 + period;
    uint64_t composed = b.frames - a.frames;
    printf("wmtest frames: %u presents in 500 ms -> %lu frames composed\n", presents,
           (unsigned long)composed);
    CHECK(composed <= elapsed_ns / period + 3);
    CHECK(composed >= 2);

    /* 3. No callbacks while minimized; one soon after it is shown again. */
    sleep_ms(100);
    CHECK(wm_window_control(wm_window_id(w), WM_ACTION_MINIMIZE) == 0);
    CHECK(wait_for(WM_EVENT_VISIBLE, &(struct wm_event){ 0 }, ANSWER_MS));
    CHECK(wm_window_request_frame(w) == 0);
    CHECK(!next_frame(w, &f, 400));
    CHECK(wm_window_control(wm_window_id(w), WM_ACTION_ACTIVATE) == 0);
    CHECK(next_frame(w, &f, ANSWER_MS));

    /* 4. Only the change is repainted and copied: a 20 x 20 square, and
     *    the frame that showed it covered about that many pixels. (Other
     *    things can change in the same frame - the panel's clock - so a
     *    few tries are allowed; one must be clean.) */
    bool clean = false;
    for (int attempt = 0; attempt < 10 && !clean; attempt++) {
        sleep_ms(50);
        struct gfx_surface *s = wm_window_surface(w);
        struct gfx_rect r = gfx_rect_make(30, 40, 20, 20);
        gfx_fill_rect(s, r, gfx_rgb(0xFF, (uint8_t)(attempt * 20), 0));
        CHECK(wm_window_present(w, &r, 1) == 0);
        CHECK(wm_window_request_frame(w) == 0);
        if (!next_frame(w, &f, ANSWER_MS))
            continue;
        struct wm_ev_stats st;
        if (wm_desktop_stats(&st) != 0 || st.last_frame != f.frame)
            continue;
        printf("wmtest frames: a 20x20 change -> %lu pixels repainted (screen %lu)\n",
               (unsigned long)st.last_pixels, (unsigned long)st.screen_pixels);
        CHECK(st.last_pixels >= 400);
        clean = st.last_pixels <= 2000;
    }
    CHECK(clean);

    /* 5. A program that stops reading holds nobody up: wmtest stall asks
     *    for frames, then sleeps; ours keep coming at the rate. */
    const char *argv[] = { "wmtest", "stall" };
    int64_t child = spawn("wmtest", argv, 2);
    CHECK(child > 0);
    sleep_ms(600);                      /* it has its window and stops */
    CHECK(wm_window_animate(w, true) == 0);
    start = uptime_ms();
    int during = 0;
    while (uptime_ms() - start < 1500 && next_frame(w, &f, 1000)) {
        draw_step(w, (uint32_t)during);
        during++;
    }
    uint64_t expected = 1500000000ull / period;
    printf("wmtest frames: %d callbacks in 1.5 s beside a stalled program (%lu at full rate)\n",
           during, (unsigned long)expected);
    CHECK((uint64_t)during >= expected / 4);
    int code = -1;
    if (child > 0)
        CHECK(wait_child(child, &code) == child && code == 0);

    /* 6. Many frames cost no memory: ours and the desktop's stay put. */
    int64_t desktop = desktop_pid_of();
    CHECK(desktop > 0);
    for (int i = 0; i < 30 && next_frame(w, &f, 1000); i++)
        draw_step(w, (uint32_t)i);      /* warm up */
    uint64_t mine_before = memory_of(getpid()), desktop_before = memory_of(desktop);
    int many = 0;
    while (many < 300 && next_frame(w, &f, 1000))
        draw_step(w, (uint32_t)many++);
    CHECK(many == 300);
    uint64_t mine_after = memory_of(getpid()), desktop_after = memory_of(desktop);
    printf("wmtest frames: 300 frames: our memory %lu -> %lu, the desktop's %lu -> %lu\n",
           (unsigned long)mine_before, (unsigned long)mine_after,
           (unsigned long)desktop_before, (unsigned long)desktop_after);
    CHECK(mine_before > 0 && mine_after == mine_before);
    CHECK(desktop_before > 0 && desktop_after == desktop_before);
    CHECK(wm_window_animate(w, false) == 0);
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

/* Ask for frames, then stop reading anything for a while. */
static int stall_mode(void)
{
    struct wm_window *w = plain_window("wmtest stall", 200, 120);
    if (w == NULL)
        return 1;
    CHECK(wm_window_animate(w, true) == 0);
    struct wm_frame_info f;
    for (int i = 0; i < 5 && next_frame(w, &f, ANSWER_MS); i++)
        draw_step(w, (uint32_t)i);
    sleep_ms(3000);                     /* deaf: the desktop must cope */
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

/* ------------------------------------------------------- window list -- */

/* Our entry for window id in a fresh list, or false. */
static bool find_entry(uint32_t id, struct wm_window_entry *out)
{
    static struct wm_window_entry list[64];
    long n = wm_list_windows(list, 64);
    CHECK(n >= 0);
    for (long i = 0; i < n; i++)
        if (list[i].id == id) {
            *out = list[i];
            return true;
        }
    return false;
}

/* Wait for a change event `change` about window id. */
static bool wait_change(uint32_t id, uint32_t change, uint64_t ms)
{
    struct wm_event e;
    uint64_t deadline = uptime_ms() + ms;
    while (uptime_ms() < deadline) {
        int r = wm_wait_event(&e, deadline - uptime_ms());
        if (r < 0)
            return false;
        if (r == 1 && e.type == WM_EVENT_WINDOW_LIST && e.entry.id == id && e.change == change)
            return true;
        if (r == 1 && e.type == WM_EVENT_CLOSE && e.window != NULL)
            wm_window_close(e.window);  /* our second window, asked politely */
    }
    return false;
}

static int list_mode(void)
{
    struct wm_window *a = plain_window("wmtest list A", 200, 120);
    struct wm_window *b = plain_window("wmtest list B", 220, 130);
    if (a == NULL || b == NULL)
        return 1;
    uint32_t ida = wm_window_id(a), idb = wm_window_id(b);
    CHECK(ida != 0 && idb != 0 && ida != idb);
    sleep_ms(100);

    /* 1. Contents: both windows, oldest first, with what they are. */
    static struct wm_window_entry list[64];
    long n = wm_list_windows(list, 64);
    CHECK(n >= 2);
    int at_a = -1, at_b = -1;
    for (long i = 0; i < n; i++) {
        if (list[i].id == ida) at_a = (int)i;
        if (list[i].id == idb) at_b = (int)i;
        if (i > 0)
            CHECK(list[i].id > list[i - 1].id);
    }
    CHECK(at_a >= 0 && at_b > at_a);
    if (at_a >= 0 && at_b >= 0) {
        struct wm_window_entry *ea = &list[at_a], *eb = &list[at_b];
        CHECK(strcmp(ea->title, "wmtest list A") == 0);
        CHECK(strcmp(eb->program, "wmtest") == 0 && ea->pid == getpid());
        CHECK(strcmp(ea->icon, "app") == 0);
        CHECK((eb->state & WM_STATE_ACTIVE) && !(ea->state & WM_STATE_ACTIVE));
        CHECK(eb->state & WM_STATE_RESIZABLE);
        CHECK(!(ea->state & (WM_STATE_MINIMIZED | WM_STATE_DESKTOP)));
        CHECK(ea->workspace == 0);
    }
    /* A list can be read in small pieces too. */
    struct wm_window_entry one;
    CHECK(wm_list_windows(&one, 1) == 1);

    /* 2. Change events, for our own actions. */
    CHECK(wm_watch_windows(true) == 0);
    CHECK(wm_window_set_title(a, "wmtest list A2") == 0);
    CHECK(wait_change(ida, WM_CHANGE_TITLE, ANSWER_MS));
    CHECK(wm_window_control(idb, WM_ACTION_MINIMIZE) == 0);
    CHECK(wait_change(idb, WM_CHANGE_MINIMIZED, ANSWER_MS));
    struct wm_window_entry e;
    CHECK(find_entry(idb, &e) && (e.state & WM_STATE_MINIMIZED) && (e.state & WM_STATE_HIDDEN));
    CHECK(wm_window_control(idb, WM_ACTION_RESTORE) == 0);
    CHECK(wait_change(idb, WM_CHANGE_RESTORED, ANSWER_MS));
    /* Activate whichever of the two isn't active now (minimizing B may
     * have handed the focus to A already: activating the active window
     * changes nothing, so it reports nothing). */
    uint32_t other = find_entry(ida, &e) && (e.state & WM_STATE_ACTIVE) ? idb : ida;
    CHECK(wm_window_control(other, WM_ACTION_ACTIVATE) == 0);
    CHECK(wait_change(other, WM_CHANGE_ACTIVATED, ANSWER_MS));
    CHECK(find_entry(other, &e) && (e.state & WM_STATE_ACTIVE));
    /* Bad requests. */
    CHECK(wm_window_control(0x7FFFFFF0, WM_ACTION_ACTIVATE) == -ENOENT);
    CHECK(wm_window_control(ida, 99) == -EINVAL);
    /* A polite close of our own window B: we get WM_EVENT_CLOSE (and
     * close it in wait_change), the watchers see it go. */
    CHECK(wm_window_control(idb, WM_ACTION_CLOSE) == 0);
    CHECK(wait_change(idb, WM_CHANGE_CLOSED, ANSWER_MS));

    /* 3. Another program's window: seen when it appears, activated,
     *    minimized, closed politely - it leaves by itself, exit code 0. */
    const char *argv[] = { "wmtest", "victim" };
    int64_t child = spawn("wmtest", argv, 2);
    CHECK(child > 0);
    uint32_t victim = 0;
    uint64_t deadline = uptime_ms() + ANSWER_MS;
    while (victim == 0 && uptime_ms() < deadline) {
        struct wm_event ev;
        if (wm_wait_event(&ev, deadline - uptime_ms()) == 1 && ev.type == WM_EVENT_WINDOW_LIST &&
            ev.change == WM_CHANGE_CREATED && ev.entry.pid == child) {
            victim = ev.entry.id;
            CHECK(strcmp(ev.entry.title, "wmtest victim") == 0);
        }
    }
    CHECK(victim != 0);
    if (victim != 0) {
        CHECK(wm_window_control(ida, WM_ACTION_ACTIVATE) == 0);
        CHECK(wm_window_control(victim, WM_ACTION_ACTIVATE) == 0);
        CHECK(wait_change(victim, WM_CHANGE_ACTIVATED, ANSWER_MS));
        CHECK(wm_window_control(victim, WM_ACTION_MINIMIZE) == 0);
        CHECK(wait_change(victim, WM_CHANGE_MINIMIZED, ANSWER_MS));
        CHECK(wm_window_control(victim, WM_ACTION_CLOSE) == 0);
        CHECK(wait_change(victim, WM_CHANGE_CLOSED, ANSWER_MS));
    }
    int code = -1;
    if (child > 0)
        CHECK(wait_child(child, &code) == child && code == 0);
    CHECK(wm_watch_windows(false) == 0);
    wm_window_close(a);
    return failures == 0 ? 0 : 1;
}

/* A window that waits to be closed politely (exit 0), or gives up. */
static int victim_mode(void)
{
    struct wm_window *w = plain_window("wmtest victim", 180, 100);
    if (w == NULL)
        return 1;
    struct wm_event e;
    bool asked = false;
    uint64_t deadline = uptime_ms() + 20000;
    while (!asked && uptime_ms() < deadline) {
        int r = wm_wait_event(&e, deadline - uptime_ms());
        if (r < 0)
            break;
        asked = r == 1 && e.type == WM_EVENT_CLOSE && e.window == w;
    }
    CHECK(asked);
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

/* ---------------------------------------------------- the permission -- */

/* root's window: its id in TARGET_FILE; waits for DONE_FILE. It must not
 * be minimized or asked to close meanwhile. */
static int perm_target_mode(void)
{
    struct wm_window *w = plain_window("wmtest target", 180, 100);
    if (w == NULL)
        return 1;
    char text[16];
    snprintf(text, sizeof text, "%u", wm_window_id(w));
    int f = file_open(TARGET_FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(f >= 0);
    if (f >= 0) {
        CHECK(file_write(f, text, strlen(text)) == (long)strlen(text));
        handle_close(f);
    }
    struct file_info info;
    uint64_t deadline = uptime_ms() + 20000;
    bool done = false;
    while (!done && uptime_ms() < deadline) {
        struct wm_event e;
        if (wm_wait_event(&e, 100) == 1) {
            CHECK(e.type != WM_EVENT_CLOSE);
            CHECK(!(e.type == WM_EVENT_VISIBLE && !e.on));
        }
        done = file_stat(DONE_FILE, &info) == 0;
    }
    CHECK(done);
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

/* Another user: sees none of root's windows and may not touch them. */
static int perm_other_mode(void)
{
    struct account_entry me;
    CHECK(identity(&me) == 0 && me.uid != 0);
    uint32_t target = 0;
    for (int i = 0; i < 100 && target == 0; i++) {
        char text[16] = "";
        int f = file_open(TARGET_FILE, FILE_READ);
        if (f >= 0) {
            long n = file_read(f, text, sizeof text - 1);
            handle_close(f);
            if (n > 0) {
                text[n] = '\0';
                for (long k = 0; k < n && text[k] >= '0' && text[k] <= '9'; k++)
                    target = target * 10 + (uint32_t)(text[k] - '0');
            }
        }
        if (target == 0)
            sleep_ms(50);
    }
    CHECK(target != 0);
    struct wm_window *w = plain_window("wmtest other", 160, 100);
    if (w != NULL) {
        sleep_ms(100);
        static struct wm_window_entry list[64];
        long n = wm_list_windows(list, 64);
        CHECK(n >= 1);
        bool mine = false;
        for (long i = 0; i < n; i++) {
            CHECK(list[i].uid == me.uid);           /* only our user's windows */
            CHECK(list[i].id != target);
            mine |= list[i].id == wm_window_id(w);
        }
        CHECK(mine);
        CHECK(wm_window_control(target, WM_ACTION_ACTIVATE) == -EPERM);
        CHECK(wm_window_control(target, WM_ACTION_MINIMIZE) == -EPERM);
        CHECK(wm_window_control(target, WM_ACTION_CLOSE) == -EPERM);
        CHECK(wm_window_control(0x7FFFFFF0, WM_ACTION_CLOSE) == -ENOENT);
        /* Our own: allowed. */
        CHECK(wm_window_control(wm_window_id(w), WM_ACTION_MINIMIZE) == 0);
        /* Watching shows nothing of root's window either. */
        CHECK(wm_watch_windows(true) == 0);
        CHECK(wm_window_control(wm_window_id(w), WM_ACTION_ACTIVATE) == 0);
        struct wm_event e;
        uint64_t deadline = uptime_ms() + 300;
        while (uptime_ms() < deadline)
            if (wm_wait_event(&e, deadline - uptime_ms()) == 1 && e.type == WM_EVENT_WINDOW_LIST)
                CHECK(e.entry.uid == me.uid);
        CHECK(wm_watch_windows(false) == 0);
        wm_window_close(w);
    }
    int f = file_open(DONE_FILE, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(f >= 0);
    if (f >= 0)
        handle_close(f);
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r;
    if (argc == 2 && strcmp(argv[1], "raw") == 0)
        r = raw_mode();
    else if (argc == 2 && strcmp(argv[1], "gone") == 0)
        r = gone_mode();
    else if (argc == 2 && strcmp(argv[1], "frames") == 0)
        r = frames_mode();
    else if (argc == 2 && strcmp(argv[1], "stall") == 0)
        r = stall_mode();
    else if (argc == 2 && strcmp(argv[1], "list") == 0)
        r = list_mode();
    else if (argc == 2 && strcmp(argv[1], "victim") == 0)
        r = victim_mode();
    else if (argc == 2 && strcmp(argv[1], "perm-target") == 0)
        r = perm_target_mode();
    else if (argc == 2 && strcmp(argv[1], "perm-other") == 0)
        r = perm_other_mode();
    else if (argc == 1)
        r = normal_mode();
    else {
        printf("usage: wmtest [raw | gone | frames | stall | list | victim | perm-target | "
               "perm-other]\n       (run by the kernel tests, with the desktop)\n");
        return 2;
    }
    printf("wmtest%s%s: %s\n", argc == 2 ? " " : "", argc == 2 ? argv[1] : "",
           r == 0 ? "passed" : "FAILED");
    return r;
}
