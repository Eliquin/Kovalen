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
 *                   none while hidden, a hidden window's present answered
 *                   at once, a fast program paced, a stalled one
 *                   (wmtest stall) holding nobody up, a one-window change
 *                   repainting only its rectangle, no memory growth
 *   wmtest list     the window list: contents, change events, actions on
 *                   our own windows and on another program's (wmtest victim)
 *   wmtest list-flood / list-flood-raw   a watcher too busy to read its
 *                   change events: one "list again" marker, and a list
 *                   made then is right (with the library, and by hand)
 *   wmtest perm-target / perm-other   the permission rule: perm-other runs
 *                   as another user (the kernel test starts it so) and may
 *                   neither see nor touch perm-target's window
 *   wmtest dnd-target / dnd-source / dnd-raw   drag and drop: a target
 *                   window, a source dragging into it with the kernel
 *                   test's pointer, and the protocol broken by hand
 *                   (src/proc/desktop_dnd_test.c)
 *   wmtest choose-raw   the file chooser's protocol broken by hand (TK5a):
 *                   bad requests answered -EINVAL, too many -EBUSY, a
 *                   forged portal answer ignored; then it leaves with two
 *                   choosers open (the desktop must stop them)
 *   wmtest choose   the file chooser for real, with the kernel test's keys
 *                   (src/proc/desktop_chooser_test.c): Open, Save and
 *                   commit, Save and drop, Cancel, a portal that dies
 *                   mid-save
 *   wmtest choose-gone   one Save, then nothing: the kernel test presses
 *                   Save and kills this program at once (K485: no
 *                   temporary file may be left behind)
 *   wmtest fill N   opens small windows until refused, writes how many
 *                   and the refusal to /tmp/wmtest-fill.N, and keeps them
 *                   until /tmp/wmtest-fill.done exists
 *   wmtest fill-big N   the same with flip windows as big as the screen
 *                   allows (an account's budget: proc_test.c)
 *   wmtest choose-full   with the desktop's table filled by programs: an
 *                   Open, which the kernel test cancels (Esc) - the
 *                   chooser's window must still open in the slots kept
 *                   for the system's own (WINDOWS_RESERVED)
 *   wmtest keys-target [NAME] / keys-start [now] / keys-stranger /
 *          keys-fit FILE   the on-screen keyboard (src/proc/
 *                   desktop_vkeyboard_test.c): a window that writes down
 *                   every key it gets, with its origin, and every change
 *                   of focus (NAME: its files are NAME.up, NAME.keys and
 *                   NAME.done, for a second one run as root); asking the
 *                   desktop for the docked keyboard after the person's
 *                   key press in our window (now: at once, from the
 *                   background - exit 4 if the desktop couldn't be
 *                   reached); a program that is not the keyboard: refused
 *                   a no-focus window, then its keys and dock asked
 *                   through a plain window refused; and a window as big
 *                   as it may be, which says its height (the dock's room)
 *   wmtest keys-show minimize|restore   the keyboard's window, as the
 *                   taskbar would (the dock's strip follows it)
 *   wmtest mag-stranger   a program that is not the Magnifier asks for the
 *                   lens (src/proc/desktop_magnifier_test.c): refused
 *                   "not the Magnifier", the lens not shown (exit 3: not
 *                   even connected, as an agent)
 *   wmtest buffer-size   the library's check of the shared memory under a
 *                   window buffer (no desktop needed)
 *   wmtest snip-stranger  a program that is not Snip asks for a snip
 *                   (src/proc/desktop_snip_test.c): refused "not Snip",
 *                   no capture (exit 3: not even connected, as an agent)
 *   wmtest agent-desktop ID / lock-now / lock-ask / hello-hold N / hello-lib /
 *          late-create / choose-guarded / busy-keys   the desktop's trust
 *                   gates (src/proc/desktop_gates_test.c, audit 15): an
 *                   agent's program given the desktop's port refused all
 *                   but its own; the lock asked from the background and
 *                   from our window after a key press; connections of one
 *                   program held to its limit, the refusal said at once; a
 *                   window whose answer nobody waits for closed by the
 *                   library; the chooser's window not closed or hidden by
 *                   a program; key releases and a new buffer not lost to
 *                   a busy program's full backlog
 *   wmtest media    a media session (K1310 step 3; src/proc/
 *                   desktop_dnd_test.c): the library's refusals, then a
 *                   playing track with a cover; the kernel test's press
 *                   on the island's Next must come back (from the island)
 *                   and its play/pause key (from the key); killed, the
 *                   island goes with it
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
#include "wm/cursor.h"
#include "gfx/gfx.h"
#include "system_prefs.h"
#include "security.h"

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

/* WM_CREATE for a window the desktop may make smaller than asked (the
 * screen): its id (> 0) and the contents' size it got, or the error. */
static int64_t create_any(int32_t w, int32_t h, uint32_t flags, uint32_t request,
                          int32_t *got_w, int32_t *got_h)
{
    struct wm_create c;
    memset(&c, 0, sizeof c);
    c.header.type = WM_CREATE;
    c.request = request;
    c.width = w;
    c.height = h;
    c.flags = flags;
    strlcpy(c.title, "budget window", sizeof c.title);
    send(&c, sizeof c);
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    uint64_t deadline = uptime_ms() + ANSWER_MS;
    while (uptime_ms() < deadline) {
        long n = receive(data, &info, deadline - uptime_ms());
        if (n <= 0)
            break;
        const struct wm_header *hd = (const struct wm_header *)data;
        if (info.handle >= 0)
            handle_close(info.handle);  /* the buffer: not drawn into here */
        if (hd->type == WM_EV_CREATED && n == sizeof(struct wm_ev_created) &&
            ((const struct wm_ev_created *)data)->request == request) {
            *got_w = ((const struct wm_ev_created *)data)->width;
            *got_h = ((const struct wm_ev_created *)data)->height;
            return hd->window;
        }
        if (hd->type == WM_EV_FAILED && n == sizeof(struct wm_ev_failed) &&
            ((const struct wm_ev_failed *)data)->request == request)
            return ((const struct wm_ev_failed *)data)->error;
    }
    return -ETIMEDOUT;
}

/*
 * 10. A program's window budget (protocol.h, WM_PROGRAM_SCREENS): with
 * every window closed, flip windows as big as the screen allows (two
 * frames each) are made until the next would hold more pixels than the
 * budget - that one is -EDQUOT, exactly there - and a small one that
 * still fits is made after it. A WM_SET_SIZE that would pass the budget
 * changes nothing (no new buffer comes); within it, it does.
 */
static void budget_test(int32_t screen_w, int32_t screen_h, int64_t *open, size_t open_count)
{
    for (size_t i = 0; i < open_count; i++) {
        if (open[i] <= 0)
            continue;
        struct wm_header close_it = { WM_DESTROY, (uint32_t)open[i] };
        send(&close_it, sizeof close_it);
    }
    const uint64_t budget = (uint64_t)WM_PROGRAM_SCREENS * (uint64_t)screen_w * (uint64_t)screen_h;
    int64_t made[WM_WINDOWS_PER_PROGRAM];
    size_t count = 0;
    uint64_t used = 0;
    bool refused = false;
    while (count < WM_WINDOWS_PER_PROGRAM && !refused) {
        int32_t w = 0, h = 0;
        int64_t id = create_any(WM_WINDOW_MAX_SIDE, WM_WINDOW_MAX_SIDE,
                                WM_FLAG_FLIP | WM_FLAG_RESIZABLE, 100 + (uint32_t)count, &w, &h);
        if (id == -EDQUOT) {
            refused = true;
            break;
        }
        CHECK(id > 0 && w > 0 && h > 0 && w <= screen_w && h <= screen_h);
        if (id <= 0)
            return;
        made[count++] = id;
        used += 2ull * (uint64_t)w * (uint64_t)h;
        CHECK(used <= budget);
    }
    /* Refused, and only because the next would not have fitted: a window
     * the screen's size, less its frame, is more than half a screen. */
    CHECK(refused);
    CHECK(count >= 2 && count < WM_WINDOWS_PER_PROGRAM);
    printf("wmtest: window budget: %u big flip windows (%llu of %llu pixels), the next -EDQUOT\n",
           (unsigned)count, (unsigned long long)used, (unsigned long long)budget);
    /* A small one still fits (64 x 64 x 1 frame), unless what is left is
     * smaller than that. */
    int32_t w = 0, h = 0;
    int64_t small = create_any(WM_WINDOW_MIN_SIDE, WM_WINDOW_MIN_SIDE, WM_FLAG_RESIZABLE, 140, &w, &h);
    if (budget - used >= (uint64_t)WM_WINDOW_MIN_SIDE * WM_WINDOW_MIN_SIDE) {
        CHECK(small > 0);
    } else {
        CHECK(small == -EDQUOT);
    }
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    if (small > 0) {
        /* Grown to the screen's size: more than is left - not done. */
        struct wm_set_size grow = { { WM_SET_SIZE, (uint32_t)small }, WM_WINDOW_MAX_SIDE,
                                    WM_WINDOW_MAX_SIDE };
        send(&grow, sizeof grow);
        long n = expect(WM_EV_RESIZE, data, &info, SILENCE_MS);
        CHECK(n == 0);
        if (n > 0 && info.handle >= 0)
            handle_close(info.handle);
        /* Full screen: the same. */
        struct wm_fullscreen full = { { WM_FULLSCREEN, (uint32_t)small }, 1, 0 };
        send(&full, sizeof full);
        n = expect(WM_EV_RESIZE, data, &info, SILENCE_MS);
        CHECK(n == 0);
        if (n > 0 && info.handle >= 0)
            handle_close(info.handle);
    }
    /* One big window gone: the small one may grow to a screen's size now
     * (one frame, in the room of two). */
    if (count > 0 && small > 0) {
        struct wm_header close_it = { WM_DESTROY, (uint32_t)made[--count] };
        send(&close_it, sizeof close_it);
        struct wm_set_size grow = { { WM_SET_SIZE, (uint32_t)small }, WM_WINDOW_MAX_SIDE,
                                    WM_WINDOW_MAX_SIDE };
        send(&grow, sizeof grow);
        long n = expect(WM_EV_RESIZE, data, &info, ANSWER_MS);
        CHECK(n == sizeof(struct wm_ev_resize));
        if (n > 0 && info.handle >= 0)
            handle_close(info.handle);
    }
    /* All gone again, for the next step. */
    for (size_t i = 0; i < count; i++) {
        struct wm_header close_it = { WM_DESTROY, (uint32_t)made[i] };
        send(&close_it, sizeof close_it);
    }
    if (small > 0) {
        struct wm_header close_it = { WM_DESTROY, (uint32_t)small };
        send(&close_it, sizeof close_it);
    }
}

/*
 * 11. A resize's new buffer is made while the shown one is still mapped
 * (until the program presents into the new one), so a bigger window
 * costs its old pixels AND its new ones for a while. Big flip windows
 * fill the budget but for R pixels; a 64 x 64 flip window (8192 pixels)
 * goes in, then grows to a size whose two frames are more than R less
 * its own 8192 but no more than R: that would pass the budget while both
 * buffers are mapped, so it is not done (no resize comes). One that
 * fits beside the old buffer is.
 */
static void budget_overshoot_test(int32_t screen_w, int32_t screen_h)
{
    const uint64_t budget = (uint64_t)WM_PROGRAM_SCREENS * (uint64_t)screen_w * (uint64_t)screen_h;
    int64_t made[WM_WINDOWS_PER_PROGRAM];
    size_t count = 0;
    uint64_t used = 0;
    int32_t max_w = 0, max_h = 0;
    while (count + 1 < WM_WINDOWS_PER_PROGRAM) {
        int32_t w = 0, h = 0;
        int64_t id = create_any(WM_WINDOW_MAX_SIDE, WM_WINDOW_MAX_SIDE,
                                WM_FLAG_FLIP | WM_FLAG_RESIZABLE, 200 + (uint32_t)count, &w, &h);
        if (id == -EDQUOT)
            break;
        CHECK(id > 0);
        if (id <= 0)
            return;
        made[count++] = id;
        max_w = w;
        max_h = h;
        used += 2ull * (uint64_t)w * (uint64_t)h;
    }
    const uint64_t area = (uint64_t)max_w * (uint64_t)max_h;
    uint64_t left = budget - used;
    if (left < 8192 + 2 * 4096 && count > 0) {
        /* Too little room for the small window and a grow: one fewer. */
        struct wm_header close_it = { WM_DESTROY, (uint32_t)made[--count] };
        send(&close_it, sizeof close_it);
        left += 2 * area;
    }
    /* Two frames of w x h: more than left - 8192, at most left. */
    int32_t want_w = 0, want_h = 0;
    for (int32_t h = max_h; h >= WM_WINDOW_MIN_SIDE && want_w == 0; h--) {
        uint64_t w = left / 2 / (uint64_t)h;
        if (w > (uint64_t)max_w || w < WM_WINDOW_MIN_SIDE)
            continue;
        if (2 * w * (uint64_t)h + 8192 > left && w * (uint64_t)h > 4096) {
            want_w = (int32_t)w;
            want_h = h;
        }
    }
    CHECK(want_w > 0);
    int32_t w = 0, h = 0;
    int64_t small = create_any(WM_WINDOW_MIN_SIDE, WM_WINDOW_MIN_SIDE,
                               WM_FLAG_FLIP | WM_FLAG_RESIZABLE, 260, &w, &h);
    CHECK(small > 0 && w == WM_WINDOW_MIN_SIDE && h == WM_WINDOW_MIN_SIDE);
    if (small > 0 && want_w > 0) {
        printf("wmtest: budget left %llu: 64 x 64 flip grown to %d x %d is not done\n",
               (unsigned long long)left, want_w, want_h);
        _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
        struct port_message_info info;
        struct wm_set_size grow = { { WM_SET_SIZE, (uint32_t)small }, want_w, want_h };
        send(&grow, sizeof grow);
        long n = expect(WM_EV_RESIZE, data, &info, SILENCE_MS);
        CHECK(n == 0);
        if (n > 0 && info.handle >= 0)
            handle_close(info.handle);
        /* Fitting beside its old 8192: done. */
        int32_t fit_h = want_h;
        int32_t fit_w = (int32_t)((left - 8192) / 2 / (uint64_t)fit_h);
        if (fit_w > want_w)
            fit_w = want_w;
        if (fit_w > WM_WINDOW_MIN_SIDE && (uint64_t)fit_w * (uint64_t)fit_h > 4096) {
            struct wm_set_size fit = { { WM_SET_SIZE, (uint32_t)small }, fit_w, fit_h };
            send(&fit, sizeof fit);
            n = expect(WM_EV_RESIZE, data, &info, ANSWER_MS);
            CHECK(n == sizeof(struct wm_ev_resize));
            if (n > 0 && info.handle >= 0)
                handle_close(info.handle);
        }
    }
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
    const int32_t screen_w = welcome->screen_width, screen_h = welcome->screen_height;

    /* 3b. The person's choices follow the welcome (K481): whole, from the
     * desktop, and well formed. */
    n = expect(WM_EV_SETTINGS, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_settings));
    CHECK(info.sender_pid == desktop_pid && info.handle < 0);
    if (n == sizeof(struct wm_ev_settings))
        CHECK(system_choices_valid(&((const struct wm_ev_settings *)data)->choices));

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

    /* 6. Up to WM_WINDOWS_PER_PROGRAM windows (32: a document editor's
     * documents, dialogs and tool windows), then -EMFILE. */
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

    /* 8e. WM_SET_SIZE (K481): a window not ours, or a cut-off message,
     * changes nothing; ours gets a new buffer at the size asked, and one
     * below the smallest side is raised to it. */
    struct wm_set_size grow = { { WM_SET_SIZE, 0x7FFFFFF0 }, 300, 200 };
    send(&grow, sizeof grow);
    grow.header.window = (uint32_t)ids[3];
    send(&grow, sizeof grow - 4);
    CHECK(expect(WM_EV_RESIZE, data, &info, SILENCE_MS) == 0);
    send(&grow, sizeof grow);
    n = expect(WM_EV_RESIZE, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_resize));
    if (n == sizeof(struct wm_ev_resize)) {
        const struct wm_ev_resize *r = (const void *)data;
        CHECK(r->header.window == (uint32_t)ids[3] && r->width == 300 && r->height == 200);
        CHECK(info.handle >= 0);
        uint32_t serial = r->serial;
        if (info.handle >= 0)
            handle_close(info.handle);
        /* Show the new buffer: the desktop sends one buffer at a time, and
         * the next size only once this one is in use. */
        ok.serial = serial;
        send(&ok, sizeof ok - sizeof ok.rects + sizeof ok.rects[0]);
        CHECK(expect(WM_EV_PRESENTED, data, &info, ANSWER_MS) > 0);
    } else if (n > 0 && info.handle >= 0) {
        handle_close(info.handle);
    }
    struct wm_set_size tiny = { { WM_SET_SIZE, (uint32_t)ids[3] }, 1, -7 };
    send(&tiny, sizeof tiny);
    n = expect(WM_EV_RESIZE, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_resize));
    if (n == sizeof(struct wm_ev_resize)) {
        const struct wm_ev_resize *r = (const void *)data;
        CHECK(r->width == WM_WINDOW_MIN_SIDE && r->height == WM_WINDOW_MIN_SIDE);
    }
    if (info.handle >= 0)
        handle_close(info.handle);

    /* 9. Closing one makes room for another; the desktop still works. */
    struct wm_header close_one = { WM_DESTROY, (uint32_t)ids[0] };
    send(&close_one, sizeof close_one);
    ids[0] = create(150, 100, 0, 40);
    CHECK(ids[0] > 0);
    CHECK(create(150, 100, 0, 41) == -EMFILE);

    /* 10. The budget of pixels (budget_test). */
    budget_test(screen_w, screen_h, ids, WM_WINDOWS_PER_PROGRAM);
    /* 11. A resize costs both buffers until it is drawn. */
    budget_overshoot_test(screen_w, screen_h);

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
    struct system_choices choices;          /* K481: they came with the welcome */
    CHECK(wm_system_choices(&choices) && system_choices_valid(&choices));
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

/*
 * frames_mode step 4: a 20 x 20 square presented, a frame asked for, and
 * the pixels repainted counted over EVERY frame composed from just
 * before the present up to the one that answered the request - not the
 * answering frame alone. K844: the desktop composes as soon as damage
 * comes to an idle slot, so the present can be shown by one frame and
 * the request (which reaches it a moment later, or after a preemption on
 * one CPU) answered by the next, which repainted 0 pixels; reading only
 * that frame's count failed now and then. With `shown_first` the test
 * makes that order on purpose: it waits until the desktop's frame count
 * has moved past the present before asking for the frame.
 *
 * Other things can change meanwhile (the panel's clock), so a few tries
 * are allowed; one must be clean (400-2000 pixels). A present that was
 * never repainted counts 0 every time and fails.
 */
static bool square_repaint_is_clean(struct wm_window *w, bool shown_first)
{
    for (int attempt = 0; attempt < 10; attempt++) {
        sleep_ms(50);
        struct wm_ev_stats a, st;
        if (wm_desktop_stats(&a) != 0)
            continue;
        struct gfx_surface *s = wm_window_surface(w);
        struct gfx_rect r = gfx_rect_make(30, 40, 20, 20);
        gfx_fill_rect(s, r, gfx_rgb(0xFF, (uint8_t)(attempt * 20), shown_first ? 0x80 : 0));
        CHECK(wm_window_present(w, &r, 1) == 0);
        if (shown_first) {
            /* The present's own frame first (ANSWER_MS at most). */
            uint64_t start = uptime_ms();
            bool shown = false;
            while (!shown && uptime_ms() - start < ANSWER_MS) {
                if (wm_desktop_stats(&st) == 0 && st.frames > a.frames)
                    shown = true;
                else
                    sleep_ms(5);
            }
            if (!shown)
                continue;
        }
        CHECK(wm_window_request_frame(w) == 0);
        struct wm_frame_info f;
        if (!next_frame(w, &f, ANSWER_MS))
            continue;
        if (wm_desktop_stats(&st) != 0 || st.last_frame != f.frame)
            continue;                   /* a later frame came in between */
        uint64_t repainted = st.pixels - a.pixels;
        printf("wmtest frames: a 20x20 change%s -> %lu pixels repainted over %lu frame(s), "
               "%lu in the answering one (screen %lu)\n",
               shown_first ? " shown before the request" : "", (unsigned long)repainted,
               (unsigned long)(st.frames - a.frames), (unsigned long)st.last_pixels,
               (unsigned long)st.screen_pixels);
        CHECK(repainted >= 400);
        if (repainted <= 2000)
            return true;
    }
    return false;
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

    /* 3b. A present that damages nothing (its window minimized) is
     *     answered at once (audit 15, r4 X9): before, its WM_EV_PRESENTED
     *     waited for some unrelated frame - up to the library's 1 s
     *     time-out on an idle desktop. A flip window shows it: it is
     *     ready for the next frame only once the last one is answered. */
    {
        int err = 0;
        struct wm_window *flip = wm_window_open("wmtest acks", 120, 90, WM_FLAG_FLIP, "app",
                                                &err);
        CHECK(flip != NULL);
        if (flip != NULL) {
            gfx_clear(wm_window_surface(flip), gfx_rgb(0x20, 0x40, 0x60));
            CHECK(wm_window_present(flip, NULL, 0) == 0);
            uint64_t until = uptime_ms() + ANSWER_MS;
            while (!wm_window_ready(flip) && uptime_ms() < until)
                wm_wait_event(&(struct wm_event){ 0 }, 10);
            CHECK(wm_window_ready(flip));
            CHECK(wm_window_control(wm_window_id(flip), WM_ACTION_MINIMIZE) == 0);
            sleep_ms(300);              /* minimized, and the frames for it done */
            uint64_t slowest = 0;
            for (int i = 0; i < 3; i++) {
                while (wm_wait_event(&(struct wm_event){ 0 }, 0) == 1)
                    ;
                gfx_clear(wm_window_surface(flip), gfx_rgb((uint8_t)(0x40 * i), 0x40, 0x60));
                uint64_t sent = uptime_ms();
                CHECK(wm_window_present(flip, NULL, 0) == 0);
                while (!wm_window_ready(flip) && uptime_ms() - sent < 2000)
                    wm_wait_event(&(struct wm_event){ 0 }, 5);
                uint64_t took = uptime_ms() - sent;
                if (took > slowest)
                    slowest = took;
                sleep_ms(150);
            }
            printf("wmtest frames: a hidden window's present answered within %lu ms\n",
                   (unsigned long)slowest);
            CHECK(slowest < 300);
            wm_window_close(flip);
        }
    }

    /* 4. Only the change is repainted and copied: a 20 x 20 square. Both
     *    ways the frames can fall (K844): the present and the frame
     *    request in the same frame, and the present shown first by a
     *    frame of its own (an idle desktop composes at once) with the
     *    callback answered by a later frame that repainted nothing. */
    CHECK(square_repaint_is_clean(w, false));
    CHECK(square_repaint_is_clean(w, true));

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

/* ----------------------------------------- the window list's overflow -- */

/*
 * K123: a watcher that reads nothing while windows change loses change
 * events (its port and the desktop's backlog for it fill up). The
 * desktop then sends ONE WM_EV_WINDOW_LIST_OVERFLOW once it reads again,
 * and the library turns it into one WM_CHANGE_LIST_AGAIN; a list made
 * then is right. Window A is retitled FLOOD_TITLES times, B is closed
 * half-way, C stays as it was.
 */
#define FLOOD_TITLES   300
#define FLOOD_FINAL    "flood final"

/* Window id's entry in list[0..n), or NULL. */
static const struct wm_window_entry *entry_in(const struct wm_window_entry *list, long n,
                                              uint32_t id)
{
    for (long i = 0; i < n; i++)
        if (list[i].id == id)
            return &list[i];
    return NULL;
}

static void check_flooded_list(const struct wm_window_entry *list, long n, uint32_t ida,
                               uint32_t idb, uint32_t idc)
{
    const struct wm_window_entry *a = entry_in(list, n, ida);
    CHECK(a != NULL && strcmp(a->title, FLOOD_FINAL) == 0);
    CHECK(entry_in(list, n, idb) == NULL);      /* closed while we were deaf */
    CHECK(entry_in(list, n, idc) != NULL);
}

static int list_flood_mode(void)
{
    struct wm_window *a = plain_window("flood A", 200, 120);
    struct wm_window *b = plain_window("flood B", 200, 120);
    struct wm_window *c = plain_window("flood C", 200, 120);
    if (a == NULL || b == NULL || c == NULL)
        return 1;
    uint32_t ida = wm_window_id(a), idb = wm_window_id(b), idc = wm_window_id(c);
    sleep_ms(100);
    CHECK(wm_watch_windows(true) == 0);

    /* Deaf: change things, read nothing. A title the desktop's full
     * queue refuses is kept by the library and sent from the next
     * wm_wait_event (title-kept tests that); go at its pace here all the
     * same, and pause before the two changes that must arrive. */
    char title[WM_TITLE_MAX];
    for (int i = 0; i < FLOOD_TITLES; i++) {
        snprintf(title, sizeof title, "flood %d", i);
        CHECK(wm_window_set_title(a, title) == 0);
        if (i % 8 == 7)
            sleep_ms(2);
        if (i == FLOOD_TITLES / 2) {
            sleep_ms(50);
            wm_window_close(b);
        }
    }
    sleep_ms(50);
    CHECK(wm_window_set_title(a, FLOOD_FINAL) == 0);
    sleep_ms(300);

    /* Awake: the marker comes, after fewer title changes than were made. */
    int titles = 0, again = 0;
    struct wm_event e;
    uint64_t deadline = uptime_ms() + ANSWER_MS;
    while (again == 0 && uptime_ms() < deadline) {
        int r = wm_wait_event(&e, deadline - uptime_ms());
        if (r < 0)
            break;
        if (r == 1 && e.type == WM_EVENT_WINDOW_LIST && e.change == WM_CHANGE_TITLE)
            titles++;
        if (r == 1 && e.type == WM_EVENT_WINDOW_LIST && e.change == WM_CHANGE_LIST_AGAIN) {
            again++;
            CHECK(e.window == NULL && e.entry.id == 0);
        }
    }
    printf("wmtest list-flood: %d title changes made, %d seen before the marker\n",
           FLOOD_TITLES + 1, titles);
    CHECK(again == 1);
    CHECK(titles < FLOOD_TITLES + 1);

    /* Listing again gives the windows as they are now. */
    static struct wm_window_entry list[64];
    long n = wm_list_windows(list, 64);
    CHECK(n >= 2);
    check_flooded_list(list, n, ida, idb, idc);

    /* Nothing more is lost now: at most one more marker (the library may
     * have made the first from an overflow of its own queue, before the
     * desktop's came), and a new change comes through as a change. */
    deadline = uptime_ms() + SILENCE_MS;
    while (uptime_ms() < deadline)
        if (wm_wait_event(&e, deadline - uptime_ms()) == 1 && e.type == WM_EVENT_WINDOW_LIST &&
            e.change == WM_CHANGE_LIST_AGAIN)
            again++;
    CHECK(again <= 2);
    CHECK(wm_window_set_title(c, "flood C2") == 0);
    CHECK(wait_change(idc, WM_CHANGE_TITLE, ANSWER_MS));
    CHECK(wm_watch_windows(false) == 0);
    wm_window_close(c);
    wm_window_close(a);
    return failures == 0 ? 0 : 1;
}

/* Send to the desktop, waiting while its queue is full. */
static void send_surely(const void *data, size_t size)
{
    int err;
    uint64_t deadline = uptime_ms() + ANSWER_MS;
    while ((err = port_send(server, data, size, NO_HANDLE, 0)) == -EAGAIN &&
           uptime_ms() < deadline)
        sleep_ms(1);
    CHECK(err == 0);
}

static void raw_title(uint32_t window, const char *text)
{
    struct wm_set_title t;
    memset(&t, 0, sizeof t);
    t.header.type = WM_SET_TITLE;
    t.header.window = window;
    strlcpy(t.title, text, sizeof t.title);
    send_surely(&t, sizeof t);
}

/* The window list by hand, page by page, into list[0..max); the count. */
static long raw_list(struct wm_window_entry *list, long max)
{
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    long count = 0;
    uint32_t after = 0;
    for (uint32_t page = 0; page < 8; page++) {
        struct wm_list_windows ask = { { WM_LIST_WINDOWS, 0 }, 900 + page, after };
        send_surely(&ask, sizeof ask);
        bool more = false;
        for (;;) {
            long n = receive(data, &info, ANSWER_MS);
            CHECK(n > 0);
            if (n <= 0)
                return count;
            if (info.handle >= 0)
                handle_close(info.handle);
            const struct wm_header *h = (const struct wm_header *)data;
            if (h->type == WM_EV_WINDOW && n == sizeof(struct wm_ev_window) && count < max) {
                list[count++] = ((const struct wm_ev_window *)data)->entry;
                after = list[count - 1].id;
            } else if (h->type == WM_EV_WINDOW_LIST_END &&
                       n == sizeof(struct wm_ev_window_list_end)) {
                more = ((const struct wm_ev_window_list_end *)data)->more != 0;
                break;
            }
        }
        if (!more)
            break;
    }
    return count;
}

/* The same by hand, to count exactly: every change is either seen or
 * counted in the one marker's `lost`, and the marker comes after all
 * that was waiting (here: after every change, all made before we read). */
/* A title (and a cursor) the desktop's full queue refused must still
 * arrive: the library keeps the newest and sends it from wm_wait_event.
 * Before, it was dropped while the caller was told 0 - a playing video
 * kept "Video Player" as its title and its pointer never hid. Titles
 * are sent as fast as the loop goes, far faster than the desktop takes
 * them, so the last ones meet a full queue; then nothing more is sent by
 * hand and the list must show the last. */
#define KEPT_TITLES 4000
#define KEPT_LAST   "title kept: the last"
static int title_kept_mode(void)
{
    struct wm_window *a = plain_window("title kept", 200, 120);
    if (a == NULL)
        return 1;
    uint32_t ida = wm_window_id(a);
    sleep_ms(100);
    char title[WM_TITLE_MAX];
    for (int i = 0; i < KEPT_TITLES; i++) {
        snprintf(title, sizeof title, "title kept %d", i);
        CHECK(wm_window_set_title(a, title) == 0);
        CHECK(wm_window_set_cursor(a, (i & 1) ? WM_CURSOR_TEXT : WM_CURSOR_ARROW) == 0);
    }
    CHECK(wm_window_set_title(a, KEPT_LAST) == 0);
    CHECK(wm_window_set_cursor(a, WM_CURSOR_NONE) == 0);
    /* Only the library's own loop from here: it sends what was kept. */
    struct wm_event e;
    uint64_t deadline = uptime_ms() + 1500;
    while (uptime_ms() < deadline)
        if (wm_wait_event(&e, deadline - uptime_ms()) < 0)
            break;
    static struct wm_window_entry list[64];
    long n = wm_list_windows(list, 64);
    const struct wm_window_entry *me = entry_in(list, n, ida);
    CHECK(me != NULL);
    if (me != NULL && strcmp(me->title, KEPT_LAST) != 0)
        printf("wmtest title-kept: the desktop shows \"%s\"\n", me->title);
    CHECK(me != NULL && strcmp(me->title, KEPT_LAST) == 0);
    wm_window_close(a);
    return failures == 0 ? 0 : 1;
}

static int list_flood_raw_mode(void)
{
    server = port_lookup(WM_PORT_NAME);
    events = port_create();
    CHECK(server >= 0 && events >= 0);
    if (server < 0 || events < 0)
        return 1;
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    struct wm_hello hello = { { WM_HELLO, 0 }, WM_PROTOCOL_VERSION, 0 };
    CHECK(port_send(server, &hello, sizeof hello, events, RIGHT_SEND) == 0);
    if (expect(WM_EV_WELCOME, data, &info, ANSWER_MS) != sizeof(struct wm_ev_welcome))
        return 1;
    desktop_pid = info.sender_pid;
    int64_t ida = create(160, 100, 0, 1), idb = create(160, 100, 0, 2);
    int64_t idc = create(160, 100, 0, 3);
    CHECK(ida > 0 && idb > 0 && idc > 0);
    if (ida <= 0 || idb <= 0 || idc <= 0)
        return 1;
    struct wm_watch_windows watch = { { WM_WATCH_WINDOWS, 0 }, 1, 0 };
    send_surely(&watch, sizeof watch);

    char title[WM_TITLE_MAX];
    for (int i = 0; i < FLOOD_TITLES; i++) {
        snprintf(title, sizeof title, "flood %d", i);
        raw_title((uint32_t)ida, title);
        if (i == FLOOD_TITLES / 2) {
            struct wm_header destroy = { WM_DESTROY, (uint32_t)idb };
            send_surely(&destroy, sizeof destroy);
        }
    }
    raw_title((uint32_t)ida, FLOOD_FINAL);
    sleep_ms(300);

    int changes = 0, markers = 0, after_marker = 0;
    uint32_t lost = 0;
    for (;;) {
        long n = receive(data, &info, SILENCE_MS);
        if (n <= 0)
            break;
        if (info.handle >= 0)
            handle_close(info.handle);
        const struct wm_header *h = (const struct wm_header *)data;
        if (h->type == WM_EV_WINDOW_CHANGED && n == sizeof(struct wm_ev_window)) {
            changes++;
            after_marker += markers > 0;
        } else if (h->type == WM_EV_WINDOW_LIST_OVERFLOW &&
                   n == sizeof(struct wm_ev_window_list_overflow)) {
            const struct wm_ev_window_list_overflow *m = (const void *)data;
            CHECK(info.sender_pid == desktop_pid && h->window == 0 && m->reserved == 0);
            markers++;
            lost += m->lost;
        }
    }
    printf("wmtest list-flood-raw: %d changes seen, %d marker(s) for %u lost\n", changes,
           markers, lost);
    CHECK(markers == 1);
    CHECK(lost > 0);
    CHECK(after_marker == 0);
    /* FLOOD_TITLES + 1 titles and B's closing at least (focus changes
     * may add some). */
    CHECK((uint32_t)changes + lost >= FLOOD_TITLES + 2);

    static struct wm_window_entry list[64];
    long count = raw_list(list, 64);
    check_flooded_list(list, count, (uint32_t)ida, (uint32_t)idb, (uint32_t)idc);
    /* Leaving without closing: the desktop removes our windows. */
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

/* ---------------------------------------------------- drag and drop -- */

/*
 * The drag-and-drop protocol (protocol.h, "DRAG AND DROP"), driven by the
 * kernel test src/proc/desktop_dnd_test.c with a real pointer:
 *   dnd-target  a window as big as the screen allows: answers every drag
 *               over it (Ctrl held: copy, else move) and checks what it
 *               is told - the paths, the modifiers, the drop;
 *   dnd-source  a small window on top of it: four drags of two paths -
 *               dropped (move), dropped with Ctrl (copy), cancelled with
 *               Esc, dropped where nothing takes it - then a fifth of
 *               DND_MANY paths, too many for pieces: it goes in shared
 *               memory (K263), and the target checks every one; and what
 *               the library refuses before asking the desktop;
 *   dnd-raw     speaks the protocol by hand and breaks its rules: drags
 *               nobody started, other programs' windows, payloads too big,
 *               bad paths, pieces out of order, a second drag at once,
 *               the paths' copy written to, cancels that aren't its own;
 *               and big drags in shared memory gone wrong: none attached,
 *               a port instead, too little of it for what is announced,
 *               more than the limits, a list badly formed inside it.
 */
#define DND_TARGET_FILE "/tmp/dnd.target"
#define DND_SOURCE_FILE "/tmp/dnd.source"
#define DND_ROUND_FILE  "/tmp/dnd.round"        /* + the round's number */
#define DND_RAW_READY   "/tmp/dnd.raw-ready"
#define DND_RAW_REPRESS "/tmp/dnd.raw-repress"
#define DND_RAW_RELEASE "/tmp/dnd.raw-release"
#define DND_DONE_FILE   "/tmp/dnd.done"

static const char *const dnd_paths[] = { "/tmp/dnd one.txt", "/tmp/dnd-folder" };

/* The big drag (round 5): more paths than WM_DRAG_PATHS_MAX, and more
 * bytes than WM_DRAG_BYTES_MAX (1000 x 27 bytes), so the library sends
 * them in shared memory. They need not exist: nobody copies them. */
#define DND_MANY 1000
#define DND_MANY_FORMAT "/tmp/dnd-many/item %04u.txt"
_Static_assert(DND_MANY > WM_DRAG_PATHS_MAX && DND_MANY * 27 > WM_DRAG_BYTES_MAX,
               "round 5 must be too big for pieces");
static char dnd_many_text[DND_MANY][32];
static const char *dnd_many[DND_MANY];

static void make_many(void)
{
    for (unsigned i = 0; i < DND_MANY; i++) {
        snprintf(dnd_many_text[i], sizeof dnd_many_text[i], DND_MANY_FORMAT, i);
        dnd_many[i] = dnd_many_text[i];
    }
}

static void write_file(const char *path, const char *text)
{
    int f = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    CHECK(f >= 0);
    if (f >= 0) {
        CHECK(file_write(f, text, strlen(text)) == (long)strlen(text));
        handle_close(f);
    }
}

static bool exists(const char *path)
{
    struct file_info info;
    return file_stat(path, &info) == 0;
}

static bool same_paths(const struct wm_drag_info *d)
{
    if (d->count != 2 || d->paths == NULL)
        return false;
    return strcmp(d->paths[0], dnd_paths[0]) == 0 && strcmp(d->paths[1], dnd_paths[1]) == 0;
}

/* Round 5's list, every path of it, in order. */
static bool many_paths(const struct wm_drag_info *d)
{
    if (d->count != DND_MANY || d->paths == NULL)
        return false;
    for (unsigned i = 0; i < DND_MANY; i++)
        if (strcmp(d->paths[i], dnd_many[i]) != 0)
            return false;
    return true;
}

static int dnd_target_mode(void)
{
    struct wm_window *w = plain_window("wmtest dnd target", 4096, 4096);
    if (w == NULL)
        return 1;
    char text[16];
    snprintf(text, sizeof text, "%u", wm_window_id(w));
    write_file(DND_TARGET_FILE, text);
    make_many();
    int enters = 0, leaves = 0, drops = 0, many_drops = 0;
    uint32_t actions[5] = { 0, 0, 0, 0, 0 };
    uint32_t inside = 0;                /* the drag over us now, 0: none */
    uint64_t deadline = uptime_ms() + 90000;
    while (!exists(DND_DONE_FILE) && uptime_ms() < deadline) {
        struct wm_event e;
        if (wm_wait_event(&e, 100) != 1)
            continue;
        switch (e.type) {
        case WM_EVENT_DRAG_ENTER:
            CHECK(inside == 0);
            inside = e.drag.id;
            enters++;
            /* fall through */
        case WM_EVENT_DRAG_OVER: {
            CHECK(e.drag.id == inside);
            CHECK(same_paths(&e.drag) || many_paths(&e.drag));
            CHECK(e.drag.actions == (WM_DRAG_COPY | WM_DRAG_MOVE));
            uint32_t action = e.drag.modifiers & MOD_CTRL ? WM_DRAG_COPY : WM_DRAG_MOVE;
            CHECK(wm_drag_answer(w, e.drag.id, action) == 0);
            break;
        }
        case WM_EVENT_DRAG_LEAVE:
            CHECK(e.drag.id == inside);
            inside = 0;
            leaves++;
            break;
        case WM_EVENT_DROP:
            CHECK(e.drag.id == inside);
            CHECK(same_paths(&e.drag) || many_paths(&e.drag));
            if (many_paths(&e.drag))
                many_drops++;
            if (drops < 5)
                actions[drops] = e.drag.action;
            drops++;
            inside = 0;
            break;
        default:
            break;
        }
    }
    printf("wmtest dnd-target: %d enters, %d leaves, %d drops (%d of %d paths)\n", enters,
           leaves, drops, many_drops, DND_MANY);
    CHECK(exists(DND_DONE_FILE));
    /* Round 1 dropped (a move), 2 with Ctrl (a copy); 3 was cancelled
     * over us (Esc: a leave), 4 left us for the panel; 5 dropped the big
     * list (a move), every path of it here. */
    CHECK(drops == 3);
    CHECK(actions[0] == WM_DRAG_MOVE);
    CHECK(actions[1] == WM_DRAG_COPY);
    CHECK(actions[2] == WM_DRAG_MOVE);
    CHECK(many_drops == 1);
    CHECK(enters >= 5);
    CHECK(leaves >= 2);
    CHECK(inside == 0);
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

/* Wait for the left button to go down in our window, then for the
 * pointer to move a few pixels with it held. False if it didn't happen. */
static bool wait_drag_gesture(uint64_t ms)
{
    uint64_t deadline = uptime_ms() + ms;
    bool pressed = false;
    int32_t x0 = 0, y0 = 0;
    while (uptime_ms() < deadline) {
        struct wm_event e;
        if (wm_wait_event(&e, 100) != 1 || e.type != WM_EVENT_POINTER)
            continue;
        const struct input_event *in = &e.input;
        if ((in->changed & BUTTON_LEFT) && (in->buttons & BUTTON_LEFT)) {
            pressed = true;
            x0 = in->x;
            y0 = in->y;
        } else if (pressed && !(in->buttons & BUTTON_LEFT)) {
            pressed = false;
        } else if (pressed) {
            int32_t dx = in->x - x0, dy = in->y - y0;
            if (dx * dx + dy * dy >= 36)
                return true;
        }
    }
    return false;
}

/* Wait for our drag's end; its result and action. */
static bool wait_drag_done(uint32_t id, uint32_t *result, uint32_t *action, uint64_t ms)
{
    uint64_t deadline = uptime_ms() + ms;
    while (uptime_ms() < deadline) {
        struct wm_event e;
        if (wm_wait_event(&e, 100) != 1)
            continue;
        /* A drag over our own window is not answered: refused. */
        if (e.type == WM_EVENT_DRAG_DONE) {
            CHECK(e.drag.id == id);
            *result = e.drag.result;
            *action = e.drag.action;
            return true;
        }
    }
    return false;
}

static int dnd_source_mode(void)
{
    struct wm_window *w = plain_window("wmtest dnd source", 200, 150);
    if (w == NULL)
        return 1;
    uint32_t id = 0;
    make_many();
    /* What the library refuses itself, and the desktop without a press. */
    static const char *too_many[WM_DRAG_SHARED_PATHS_MAX + 1];
    for (size_t i = 0; i < WM_DRAG_SHARED_PATHS_MAX + 1; i++)
        too_many[i] = "/tmp/x";
    CHECK(wm_drag_start(w, too_many, WM_DRAG_SHARED_PATHS_MAX + 1, WM_DRAG_COPY, &id) ==
          -E2BIG);
    /* Over the pieces' limits, not the shared ones: the desktop is asked
     * (in shared memory), and says no press. */
    CHECK(wm_drag_start(w, too_many, WM_DRAG_PATHS_MAX + 1, WM_DRAG_COPY, &id) == -EPERM);
    CHECK(wm_drag_start(w, dnd_many, DND_MANY, WM_DRAG_COPY, &id) == -EPERM);
    const char *relative[] = { "tmp/x" };
    CHECK(wm_drag_start(w, relative, 1, WM_DRAG_COPY, &id) == -EINVAL);
    const char *dots[] = { "/tmp/../etc" };
    CHECK(wm_drag_start(w, dots, 1, WM_DRAG_COPY, &id) == -EINVAL);
    static char long_path[FILE_PATH_MAX + 8];
    long_path[0] = '/';
    memset(long_path + 1, 'a', FILE_PATH_MAX + 2);
    const char *too_long[] = { long_path };
    CHECK(wm_drag_start(w, too_long, 1, WM_DRAG_COPY, &id) == -ENAMETOOLONG);
    CHECK(wm_drag_start(w, dnd_paths, 2, 0, &id) == -EINVAL);
    CHECK(wm_drag_start(w, dnd_paths, 2, WM_DRAG_COPY | WM_DRAG_MOVE, &id) == -EPERM);

    write_file(DND_SOURCE_FILE, "ready");
    static const uint32_t want_result[5] = { WM_DRAG_DROPPED, WM_DRAG_DROPPED,
                                             WM_DRAG_CANCELLED, WM_DRAG_CANCELLED,
                                             WM_DRAG_DROPPED };
    static const uint32_t want_action[5] = { WM_DRAG_MOVE, WM_DRAG_COPY, 0, 0, WM_DRAG_MOVE };
    for (int round = 0; round < 5; round++) {
        bool gesture = wait_drag_gesture(20000);
        CHECK(gesture);
        if (!gesture)
            break;
        int err = round == 4
            ? wm_drag_start(w, dnd_many, DND_MANY, WM_DRAG_COPY | WM_DRAG_MOVE, &id)
            : wm_drag_start(w, dnd_paths, 2, WM_DRAG_COPY | WM_DRAG_MOVE, &id);
        CHECK(err == 0);
        if (err != 0) {
            printf("wmtest dnd-source: round %d: wm_drag_start: %s\n", round + 1,
                   error_name(err));
            break;
        }
        CHECK(id != 0);
        if (round == 0) {
            uint32_t second;
            CHECK(wm_drag_start(w, dnd_paths, 2, WM_DRAG_COPY, &second) == -EBUSY);
        }
        uint32_t result = 0, action = 0;
        bool done = wait_drag_done(id, &result, &action, 20000);
        CHECK(done);
        CHECK(result == want_result[round]);
        CHECK(action == want_action[round]);
        printf("wmtest dnd-source: round %d: result %u, action %u\n", round + 1, result,
               action);
        char name[40];
        snprintf(name, sizeof name, "%s%d", DND_ROUND_FILE, round + 1);
        write_file(name, "done");
    }
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

/* Raw: a WM_DRAG_START; returns what WM_EV_DRAG_STARTED said (the error,
 * or 0 with *drag set), or -ETIMEDOUT if nothing came. With `wait`
 * false, the answer is not waited for (1). */
static uint32_t raw_request = 1000;

static int raw_drag_start(uint32_t window, uint32_t count, uint32_t bytes, uint32_t actions,
                          bool wait, uint32_t *drag)
{
    struct wm_drag_start m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_DRAG_START;
    m.header.window = window;
    m.request = ++raw_request;
    m.actions = actions;
    m.count = count;
    m.bytes = bytes;
    send(&m, sizeof m);
    if (!wait)
        return 1;
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    long n = expect(WM_EV_DRAG_STARTED, data, &info, ANSWER_MS);
    if (n != sizeof(struct wm_ev_drag_started))
        return -ETIMEDOUT;
    const struct wm_ev_drag_started *s = (const void *)data;
    CHECK(s->request == m.request);
    if (drag != NULL)
        *drag = s->drag;
    return s->error;
}

/* Raw: a WM_DRAG_START_SHARED with `attach` (NO_HANDLE: nothing) given
 * READ (a port: SEND); what WM_EV_DRAG_STARTED said, as raw_drag_start. */
static int raw_drag_start_shared(uint32_t window, uint32_t count, uint32_t bytes, int attach)
{
    struct wm_drag_start m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_DRAG_START_SHARED;
    m.header.window = window;
    m.request = ++raw_request;
    m.actions = WM_DRAG_COPY;
    m.count = count;
    m.bytes = bytes;
    uint32_t rights = attach == NO_HANDLE ? 0 : attach == server ? RIGHT_SEND : RIGHT_READ;
    CHECK(port_send(server, &m, sizeof m, attach, rights) == 0);
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    long n = expect(WM_EV_DRAG_STARTED, data, &info, ANSWER_MS);
    if (n != sizeof(struct wm_ev_drag_started))
        return -ETIMEDOUT;
    const struct wm_ev_drag_started *s = (const void *)data;
    CHECK(s->request == m.request);
    return s->error;
}

/* Shared memory of `size` bytes, starting with `length` bytes of `text`. */
static int shared_text(size_t size, const char *text, size_t length)
{
    int handle = shm_create(size);
    CHECK(handle >= 0);
    int err;
    char *p = handle >= 0 ? shm_map(handle, MAP_READ | MAP_WRITE, &err) : NULL;
    CHECK(p != NULL);
    if (p != NULL) {
        memcpy(p, text, length);
        memory_unmap(p);
    }
    return handle;
}

/* Big drags gone wrong (K263): each is refused, and the desktop is still
 * there to refuse the next. Our press stays ours throughout. */
static void raw_shared_refusals(uint32_t win)
{
    /* Nothing attached, or a port instead of shared memory. */
    CHECK(raw_drag_start_shared(win, 300, 9000, NO_HANDLE) == -EINVAL);
    CHECK(raw_drag_start_shared(win, 300, 9000, server) == -EINVAL);
    /* One page, 40000 bytes announced: reading them would run off the end
     * of the mapping - the kernel's size says no first. */
    int short_one = shared_text(4096, "/tmp/a", 7);
    CHECK(raw_drag_start_shared(win, 300, 40000, short_one) == -EINVAL);
    CHECK(raw_drag_start_shared(win, 1, 4097, short_one) == -EINVAL);
    /* More than any drag may carry. */
    CHECK(raw_drag_start_shared(win, WM_DRAG_SHARED_PATHS_MAX + 1, 4096, short_one) ==
          -E2BIG);
    CHECK(raw_drag_start_shared(win, 2, WM_DRAG_SHARED_BYTES_MAX + 1, short_one) == -E2BIG);
    handle_close(short_one);
    /* Enough memory, a bad list in it: two paths announced, one there
     * (the rest of the page is zeroes: empty paths), and a relative one. */
    int bad = shared_text(4096, "/tmp/a", 7);
    CHECK(raw_drag_start_shared(win, 2, 4096, bad) == -EINVAL);
    handle_close(bad);
    bad = shared_text(8192, "tmp/a", 6);
    CHECK(raw_drag_start_shared(win, 1, 6, bad) == -EINVAL);
    handle_close(bad);
}

/* Send `bytes` of `payload` in pieces from `offset` on (the request is
 * the last START's); then the answer, as raw_drag_start. */
static _Alignas(8) uint8_t saved_enter[PORT_MESSAGE_MAX];
static long saved_enter_size;
static struct port_message_info saved_enter_info;

static int raw_drag_data(uint32_t window, const char *payload, uint32_t bytes,
                         uint32_t offset, uint32_t *drag)
{
    uint32_t done = 0;
    while (done < bytes) {
        struct wm_drag_data m;
        memset(&m, 0, sizeof m);
        m.header.type = WM_DRAG_DATA;
        m.header.window = window;
        m.request = raw_request;
        m.offset = offset + done;
        m.length = bytes - done < WM_DRAG_PIECE_MAX ? bytes - done : WM_DRAG_PIECE_MAX;
        memcpy(m.data, payload + done, m.length);
        send(&m, sizeof m - sizeof m.data + m.length);
        done += m.length;
    }
    /* The answer; a DRAG_ENTER can come first (the desktop tells the
     * window under the pointer before it answers): kept for the caller. */
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    uint64_t deadline = uptime_ms() + ANSWER_MS;
    long n = 0;
    while (uptime_ms() < deadline) {
        n = receive(data, &info, deadline - uptime_ms());
        if (n <= 0)
            break;
        uint32_t type = ((const struct wm_header *)data)->type;
        if (type == WM_EV_DRAG_STARTED)
            break;
        if (type == WM_EV_DRAG_ENTER && saved_enter_size == 0) {
            memcpy(saved_enter, data, (size_t)n);
            saved_enter_size = n;
            saved_enter_info = info;
            continue;
        }
        if (info.handle >= 0)
            handle_close(info.handle);
        n = 0;
    }
    if (n != sizeof(struct wm_ev_drag_started))
        return -ETIMEDOUT;
    const struct wm_ev_drag_started *s = (const void *)data;
    CHECK(s->request == raw_request);
    if (drag != NULL)
        *drag = s->drag;
    return s->error;
}

static uint32_t read_number(const char *path)
{
    char text[16] = "";
    uint32_t value = 0;
    int f = file_open(path, FILE_READ);
    if (f >= 0) {
        long n = file_read(f, text, sizeof text - 1);
        handle_close(f);
        for (long k = 0; k < n && text[k] >= '0' && text[k] <= '9'; k++)
            value = value * 10 + (uint32_t)(text[k] - '0');
    }
    return value;
}

static int dnd_raw_mode(void)
{
    server = port_lookup(WM_PORT_NAME);
    events = port_create();
    CHECK(server >= 0 && events >= 0);
    if (server < 0 || events < 0)
        return 1;
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    struct wm_hello hello = { { WM_HELLO, 0 }, WM_PROTOCOL_VERSION, 0 };
    CHECK(port_send(server, &hello, sizeof hello, events, RIGHT_SEND) == 0);
    CHECK(expect(WM_EV_WELCOME, data, &info, ANSWER_MS) == sizeof(struct wm_ev_welcome));
    desktop_pid = info.sender_pid;
    /* As big as the screen allows (the desktop makes it smaller): its
     * contents fill the middle of the screen, where the test presses. */
    struct wm_create c;
    memset(&c, 0, sizeof c);
    c.header.type = WM_CREATE;
    c.request = 1;
    c.width = 4096;
    c.height = 4096;
    strlcpy(c.title, "wmtest dnd raw", sizeof c.title);
    send(&c, sizeof c);
    int64_t made = -ETIMEDOUT;
    if (expect(WM_EV_CREATED, data, &info, ANSWER_MS) == sizeof(struct wm_ev_created)) {
        made = ((const struct wm_header *)data)->window;
        if (info.handle >= 0)
            handle_close(info.handle);
    }
    CHECK(made > 0);
    if (made <= 0)
        return 1;
    uint32_t win = (uint32_t)made;
    struct wm_present show;
    memset(&show, 0, sizeof show);
    show.header.type = WM_PRESENT;
    show.header.window = win;
    show.serial = 1;
    send(&show, sizeof show - sizeof show.rects);
    CHECK(expect(WM_EV_PRESENTED, data, &info, ANSWER_MS) > 0);
    uint32_t drag = 0;

    /* 1. No button held in our window: nobody is dragging. */
    CHECK(raw_drag_start(win, 1, 8, WM_DRAG_COPY, true, NULL) == -EPERM);
    write_file(DND_RAW_READY, "ready");

    /* 2. The kernel test presses the button in our window. */
    bool pressed = false;
    uint64_t deadline = uptime_ms() + 20000;
    while (!pressed && uptime_ms() < deadline) {
        long n = receive(data, &info, 100);
        if (n == sizeof(struct wm_ev_input) && ((struct wm_header *)data)->type == WM_EV_INPUT) {
            const struct input_event *in = &((const struct wm_ev_input *)data)->event;
            pressed = in->type == INPUT_EVENT_POINTER && (in->buttons & BUTTON_LEFT);
        } else if (n > 0 && info.handle >= 0) {
            handle_close(info.handle);
        }
    }
    CHECK(pressed);
    if (!pressed)
        return 1;

    /* 3. Someone else's window, or none: not ours to drag from. */
    uint32_t other = read_number(DND_TARGET_FILE);
    CHECK(other != 0 && other != win);
    CHECK(raw_drag_start(other, 1, 8, WM_DRAG_COPY, true, NULL) == -ENOENT);
    CHECK(raw_drag_start(0x7FFFFFF0, 1, 8, WM_DRAG_COPY, true, NULL) == -ENOENT);

    /* 4. Announcements out of bounds. */
    CHECK(raw_drag_start(win, WM_DRAG_PATHS_MAX + 1, 4096, WM_DRAG_COPY, true, NULL) == -E2BIG);
    CHECK(raw_drag_start(win, 2, WM_DRAG_BYTES_MAX + 1, WM_DRAG_COPY, true, NULL) == -E2BIG);
    CHECK(raw_drag_start(win, 0, 8, WM_DRAG_COPY, true, NULL) == -EINVAL);
    CHECK(raw_drag_start(win, 1, 0, WM_DRAG_COPY, true, NULL) == -EINVAL);
    CHECK(raw_drag_start(win, 1, 8, 0, true, NULL) == -EINVAL);
    CHECK(raw_drag_start(win, 1, 8, WM_DRAG_COPY | 4, true, NULL) == -EINVAL);
    raw_shared_refusals(win);

    /* 5. Payloads the desktop must refuse once complete. */
    static const struct { const char *text; uint32_t bytes, count; int error; } bad[] = {
        { "abcd",               5, 1, -EINVAL },        /* not absolute         */
        { "/tmp/../x",         10, 1, -EINVAL },        /* not canonical        */
        { "/tmp/a/",            8, 1, -EINVAL },        /* a trailing '/'       */
        { "/",                  2, 1, -EINVAL },        /* the root itself      */
        { "/tmp/a\n",           8, 1, -EINVAL },        /* a control character  */
        { "/tmp/a",             7, 2, -EINVAL },        /* fewer paths than said */
        { "/tmp/a\0/tmp/b",    13, 2, -EINVAL },        /* the last one unended */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK(raw_drag_start(win, bad[i].count, bad[i].bytes, WM_DRAG_COPY, false, NULL) == 1);
        int err = raw_drag_data(win, bad[i].text, bad[i].bytes, 0, NULL);
        if (err != bad[i].error)
            printf("wmtest dnd-raw: bad payload %lu: %d\n", (unsigned long)i, err);
        CHECK(err == bad[i].error);
    }
    /* A path as long as a whole path may be, plus one. */
    static char long_payload[FILE_PATH_MAX + 2];
    long_payload[0] = '/';
    memset(long_payload + 1, 'a', FILE_PATH_MAX);
    long_payload[FILE_PATH_MAX + 1] = '\0';
    CHECK(raw_drag_start(win, 1, FILE_PATH_MAX + 2, WM_DRAG_COPY, false, NULL) == 1);
    CHECK(raw_drag_data(win, long_payload, FILE_PATH_MAX + 2, 0, NULL) == -ENAMETOOLONG);
    /* A piece out of order ends the collection. */
    CHECK(raw_drag_start(win, 1, 8, WM_DRAG_COPY, false, NULL) == 1);
    CHECK(raw_drag_data(win, "/tmp/ab", 4, 4, NULL) == -EINVAL);

    /* 6. One drag at a time; a piece for a request not the current one is
     * ignored; then a good drag, over our own window. */
    const char good[] = "/tmp/dnd one.txt\0/tmp/dnd-folder";
    uint32_t good_bytes = sizeof good;
    CHECK(raw_drag_start(win, 2, good_bytes, WM_DRAG_COPY | WM_DRAG_MOVE, false, NULL) == 1);
    uint32_t first = raw_request;
    CHECK(raw_drag_start(win, 1, 8, WM_DRAG_COPY, true, NULL) == -EBUSY);
    raw_request = first;
    int err = raw_drag_data(win, good, good_bytes, 0, &drag);
    CHECK(err == 0 && drag != 0);
    /* We are under the pointer: our window is the target. */
    long n = saved_enter_size;
    if (n > 0) {
        memcpy(data, saved_enter, (size_t)n);
        info = saved_enter_info;
    } else {
        n = expect(WM_EV_DRAG_ENTER, data, &info, ANSWER_MS);
    }
    CHECK(n == sizeof(struct wm_ev_drag));
    if (n == sizeof(struct wm_ev_drag)) {
        const struct wm_ev_drag *d = (const void *)data;
        CHECK(d->drag == drag && d->count == 2 && d->bytes == good_bytes);
        CHECK(d->actions == (WM_DRAG_COPY | WM_DRAG_MOVE));
        CHECK(info.handle >= 0);
        if (info.handle >= 0) {
            int e2 = 0;
            /* Our copy can be read - and not written. */
            CHECK(shm_map(info.handle, MAP_READ | MAP_WRITE, &e2) == NULL);
            const char *copy = shm_map(info.handle, MAP_READ, &e2);
            CHECK(copy != NULL);
            if (copy != NULL) {
                CHECK(memcmp(copy, good, good_bytes) == 0);
                memory_unmap((void *)copy);
            }
            handle_close(info.handle);
        }
    }
    struct wm_drag_answer answer = { { WM_DRAG_ANSWER, win }, drag, WM_DRAG_COPY };
    send(&answer, sizeof answer);
    /* A cancel of another drag does nothing; of ours, ends it. */
    struct wm_drag_cancel cancel = { { WM_DRAG_CANCEL, win }, drag + 77, 0 };
    send(&cancel, sizeof cancel);
    CHECK(expect(WM_EV_DRAG_DONE, data, &info, SILENCE_MS) == 0);
    cancel.drag = drag;
    send(&cancel, sizeof cancel);
    n = expect(WM_EV_DRAG_DONE, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_drag_done));
    if (n == sizeof(struct wm_ev_drag_done)) {
        const struct wm_ev_drag_done *d = (const void *)data;
        CHECK(d->drag == drag && d->result == WM_DRAG_CANCELLED);
    }

    /* 7. The drag took the press: a new one is needed. Then the button
     * let go while the list was still coming: cancelled. */
    CHECK(raw_drag_start(win, 2, good_bytes, WM_DRAG_COPY, true, NULL) == -EPERM);
    write_file(DND_RAW_REPRESS, "again");
    pressed = false;
    deadline = uptime_ms() + 20000;
    while (!pressed && uptime_ms() < deadline) {
        n = receive(data, &info, 100);
        if (n == sizeof(struct wm_ev_input) && ((struct wm_header *)data)->type == WM_EV_INPUT) {
            const struct input_event *in = &((const struct wm_ev_input *)data)->event;
            pressed = in->type == INPUT_EVENT_POINTER && (in->changed & BUTTON_LEFT) &&
                      (in->buttons & BUTTON_LEFT);
        } else if (n > 0 && info.handle >= 0) {
            handle_close(info.handle);
        }
    }
    CHECK(pressed);
    CHECK(raw_drag_start(win, 2, good_bytes, WM_DRAG_COPY, false, NULL) == 1);
    write_file(DND_RAW_RELEASE, "release");
    n = expect(WM_EV_DRAG_STARTED, data, &info, 20000);
    CHECK(n == sizeof(struct wm_ev_drag_started));
    if (n == sizeof(struct wm_ev_drag_started))
        CHECK(((const struct wm_ev_drag_started *)data)->error == -ECANCELED);
    return failures == 0 ? 0 : 1;
}


/* ------------------------------------------------ the file chooser -- */

#define CHOOSE_DIR   "/tmp/wmtest-choose"
#define CHOOSE_STEP  "/tmp/wmtest-choose.step"   /* + the step's number */

/* WM_CHOOSE by hand, after the start path's pieces. */
static void raw_choose(uint32_t request, uint8_t mode, uint32_t window, const char *start,
                       const char *name, const char *types, uint8_t reserved)
{
    size_t length = start != NULL ? strlen(start) : 0;
    if (length > 0) {
        struct wm_path_piece p;
        memset(&p, 0, sizeof p);
        p.header.type = WM_CHOOSE_PATH;
        p.request = request;
        p.length = (uint16_t)length;
        memcpy(p.bytes, start, length);
        send(&p, offsetof(struct wm_path_piece, bytes) + length);
    }
    struct wm_choose m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_CHOOSE;
    m.header.window = window;
    m.request = request;
    m.mode = mode;
    m.reserved = reserved;
    m.path_length = (uint32_t)length;
    if (name != NULL)
        memcpy(m.name, name, strnlen(name, sizeof m.name));
    if (types != NULL)
        memcpy(m.types, types, strnlen(types, sizeof m.types));
    send(&m, sizeof m);
}

/* The answer to `request`: its status, or 1 if none came in time. */
static int raw_chosen(uint32_t request, uint64_t ms)
{
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    long n = expect(WM_EV_CHOSEN, data, &info, ms);
    if (n == 0)
        return 1;
    const struct wm_ev_chosen *m = (const void *)data;
    CHECK(n == sizeof *m);
    CHECK(info.sender_pid == desktop_pid);
    CHECK(m->request == request);
    if (info.handle >= 0) {
        CHECK(m->status == 0);
        handle_close(info.handle);
    }
    return m->request == request ? m->status : 2;
}

static int choose_raw_mode(void)
{
    server = port_lookup(WM_PORT_NAME);
    events = port_create();
    CHECK(server >= 0 && events >= 0);
    if (server < 0 || events < 0)
        return 1;
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    struct wm_hello hello = { { WM_HELLO, 0 }, WM_PROTOCOL_VERSION, 0 };
    CHECK(port_send(server, &hello, sizeof hello, events, RIGHT_SEND) == 0);
    long n = expect(WM_EV_WELCOME, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_welcome));
    if (n != sizeof(struct wm_ev_welcome))
        return 1;
    desktop_pid = info.sender_pid;
    int64_t window = create(200, 120, 0, 1);
    CHECK(window > 0);

    /* 1. Request 0: nothing to answer to - silence. A cut-off one too. */
    raw_choose(0, WM_CHOOSE_OPEN, 0, NULL, "", "", 0);
    CHECK(raw_chosen(0, SILENCE_MS) == 1);
    struct wm_choose cut;
    memset(&cut, 0, sizeof cut);
    cut.header.type = WM_CHOOSE;
    cut.request = 9;
    cut.mode = WM_CHOOSE_OPEN;
    send(&cut, sizeof cut - 1);
    CHECK(raw_chosen(9, SILENCE_MS) == 1);

    /* 2. Bad requests: -EINVAL, and no chooser is started for them. */
    raw_choose(2, 9, 0, NULL, "", "", 0);                       /* mode */
    CHECK(raw_chosen(2, ANSWER_MS) == -EINVAL);
    raw_choose(3, WM_CHOOSE_OPEN, 0, NULL, "", "", 7);          /* reserved */
    CHECK(raw_chosen(3, ANSWER_MS) == -EINVAL);
    raw_choose(4, WM_CHOOSE_SAVE, 0, NULL, "../x", "", 0);      /* a '/' */
    CHECK(raw_chosen(4, ANSWER_MS) == -EINVAL);
    char long_name[WM_CHOOSE_NAME_MAX + 1];
    memset(long_name, 'a', sizeof long_name - 1);
    long_name[sizeof long_name - 1] = '\0';
    raw_choose(5, WM_CHOOSE_SAVE, 0, NULL, long_name, "", 0);   /* no '\0' */
    CHECK(raw_chosen(5, ANSWER_MS) == -EINVAL);
    raw_choose(6, WM_CHOOSE_OPEN, 0, NULL, "", "TXT", 0);       /* types */
    CHECK(raw_chosen(6, ANSWER_MS) == -EINVAL);
    raw_choose(7, WM_CHOOSE_OPEN, 0, NULL, "", "a  b", 0);
    CHECK(raw_chosen(7, ANSWER_MS) == -EINVAL);
    raw_choose(24, WM_CHOOSE_SAVE, 0, NULL, "..", "", 0);       /* not a name */
    CHECK(raw_chosen(24, ANSWER_MS) == -EINVAL);
    /* The library refuses what the desktop would (wm/choose.c), unsent. */
    CHECK(wm_choose(NULL, 25, WM_CHOOSE_SAVE, NULL, "..", NULL) == -EINVAL);
    CHECK(wm_choose(NULL, 25, WM_CHOOSE_OPEN, NULL, NULL, "a  b") == -EINVAL);
    raw_choose(8, WM_CHOOSE_OPEN, 0, "tmp", "", "", 0);         /* relative */
    CHECK(raw_chosen(8, ANSWER_MS) == -EINVAL);
    raw_choose(10, WM_CHOOSE_OPEN, 999999, NULL, "", "", 0);    /* not our window */
    CHECK(raw_chosen(10, ANSWER_MS) == -EINVAL);
    /* A start path announced but never sent; then a piece out of bounds. */
    struct wm_choose m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_CHOOSE;
    m.request = 11;
    m.mode = WM_CHOOSE_OPEN;
    m.path_length = 5;
    send(&m, sizeof m);
    CHECK(raw_chosen(11, ANSWER_MS) == -EINVAL);
    struct wm_path_piece p;
    memset(&p, 0, sizeof p);
    p.header.type = WM_CHOOSE_PATH;
    p.request = 12;
    p.offset = FILE_PATH_MAX - 4;
    p.length = 8;
    memcpy(p.bytes, "/tmp/abc", 8);
    send(&p, sizeof p);
    m.request = 12;
    m.path_length = FILE_PATH_MAX + 4;
    send(&m, sizeof m);
    CHECK(raw_chosen(12, ANSWER_MS) == -EINVAL);
    /* A piece claiming more bytes than it carries. */
    p.request = 13;
    p.offset = 0;
    p.length = 100;
    send(&p, offsetof(struct wm_path_piece, bytes) + 4);
    m.request = 13;
    m.path_length = 100;
    send(&m, sizeof m);
    CHECK(raw_chosen(13, ANSWER_MS) == -EINVAL);

    /* 3. Finishing a save that was never answered: -EINVAL. */
    struct wm_save_finish finish = { { WM_SAVE_FINISH, 0 }, 77, 1 };
    send(&finish, sizeof finish);
    n = expect(WM_EV_SAVED, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_saved));
    if (n == sizeof(struct wm_ev_saved)) {
        CHECK(((const struct wm_ev_saved *)data)->request == 77);
        CHECK(((const struct wm_ev_saved *)data)->status == -EINVAL);
    }

    /* 4. Two open choosers, then -EBUSY: a third, or a number twice. */
    raw_choose(20, WM_CHOOSE_OPEN, (uint32_t)window, "/tmp", "", "", 0);
    raw_choose(21, WM_CHOOSE_SAVE, 0, NULL, "x.txt", "txt", 0);
    raw_choose(22, WM_CHOOSE_FOLDER, 0, NULL, "", "", 0);
    CHECK(raw_chosen(22, ANSWER_MS) == -EBUSY);
    raw_choose(20, WM_CHOOSE_OPEN, 0, NULL, "", "", 0);
    CHECK(raw_chosen(20, ANSWER_MS) == -EBUSY);

    /* 5. A portal's answer forged by us (not a portal the desktop
     * started): ignored, its handle closed - nothing reaches anyone. */
    struct wm_portal_answer forged = { { WM_PORTAL_ANSWER, 0 }, 1, 0, 0, 0 };
    int file = file_open("/tmp", FILE_READ | FILE_DIRECTORY);
    CHECK(file >= 0);
    CHECK(port_send(server, &forged, sizeof forged, file, RIGHT_READ) == 0);
    for (uint32_t t = 2; t < 10; t++) {
        forged.ticket = t;
        send(&forged, sizeof forged);
    }
    struct wm_portal_saved forged_saved = { { WM_PORTAL_SAVED, 0 }, 1, 0 };
    send(&forged_saved, sizeof forged_saved);
    struct wm_portal_port forged_port = { { WM_PORTAL_PORT, 0 }, 1, 0 };
    CHECK(port_send(server, &forged_port, sizeof forged_port, events, RIGHT_SEND) == 0);
    handle_close(file);
    CHECK(raw_chosen(20, SILENCE_MS) == 1);         /* still the person's */
    CHECK(raw_chosen(21, SILENCE_MS) == 1);
    /* The desktop still answers. */
    raw_choose(23, 0, 0, NULL, "", "", 0);
    CHECK(raw_chosen(23, ANSWER_MS) == -EINVAL);

    /* Leaving with two choosers open: the desktop stops them. */
    return failures == 0 ? 0 : 1;
}

static bool read_text(const char *path, char *out, size_t size)
{
    int f = file_open(path, FILE_READ);
    if (f < 0)
        return false;
    long n = file_read(f, out, size - 1);
    handle_close(f);
    if (n < 0)
        return false;
    out[n] = '\0';
    return true;
}

/* The chooser's window shows who asks: our window's title AND our
 * program's name, which the kernel gives (a title alone could lie). */
static bool chooser_names_us(void)
{
    static struct wm_window_entry list[64];
    for (int tries = 0; tries < 50; tries++) {
        long n = wm_list_windows(list, 64);
        for (long i = 0; i < n; i++)
            if (strcmp(list[i].program, "portalk") == 0)
                return strcmp(list[i].title, "Open - wmtest chooser (wmtest)") == 0;
        sleep_ms(100);
    }
    return false;
}

/* Ask, tell the kernel test which step to press keys for, and wait. */
static bool choose_step(struct wm_window *w, int step, uint32_t mode, const char *start,
                        const char *name, const char *types, struct wm_event *e)
{
    CHECK(wm_choose(w, (uint32_t)step, mode, start, name, types) == 0);
    char path[64];
    snprintf(path, sizeof path, CHOOSE_STEP "%d", step);
    if (step == 1)
        CHECK(chooser_names_us());
    write_file(path, "");
    bool got = wait_for(WM_EVENT_CHOSEN, e, 30000);
    CHECK(got);
    if (got)
        CHECK(e->choose.request == (uint32_t)step && e->choose.mode == mode);
    return got;
}

/* A program can't kill the portal (only a process's parent may: the
 * desktop): true if the running portal was refused to us. */
static bool kill_blocked(void)
{
    static struct process_entry list[PROCESS_LIST_MAX];
    long n = process_list(list, PROCESS_LIST_MAX);
    for (long i = 0; i < n; i++)
        if (list[i].state == PROCESS_ENTRY_RUNNING && strcmp(list[i].name, "portalk") == 0)
            return kill(list[i].pid) < 0;
    return false;
}

/* ------------------------------------------- the desktop's table full -- */

#define FILL_FILE  "/tmp/wmtest-fill."
#define FILL_DONE  "/tmp/wmtest-fill.done"

static int fill_mode(const char *n, bool big)
{
    static struct wm_window *open[WM_WINDOWS_PER_PROGRAM];
    int count = 0, err = 0;
    while (count < WM_WINDOWS_PER_PROGRAM) {
        struct wm_window *w = big
            ? wm_window_open("wmtest fill", WM_WINDOW_MAX_SIDE, WM_WINDOW_MAX_SIDE,
                             WM_FLAG_FLIP | WM_FLAG_RESIZABLE, "app", &err)
            : wm_window_open("wmtest fill", 64, 64, 0, "app", &err);
        if (w == NULL)
            break;
        open[count++] = w;
        err = 0;
    }
    char path[48], text[48];
    snprintf(path, sizeof path, FILL_FILE "%s", n);
    snprintf(text, sizeof text, "%d %d", count, err);
    write_file(path, text);
    uint64_t deadline = uptime_ms() + 120000;
    while (!exists(FILL_DONE) && uptime_ms() < deadline) {
        struct wm_event e;
        (void)wm_wait_event(&e, 100);   /* keep reading: never cut off as hung */
    }
    for (int i = 0; i < count; i++)
        wm_window_close(open[i]);
    return 0;
}

static int choose_full_mode(void)
{
    CHECK(wm_connect() == 0);
    /* A program's window is refused now: only the kept slots are left. */
    int err = 0;
    struct wm_window *more = wm_window_open("wmtest one more", 64, 64, 0, "app", &err);
    CHECK(more == NULL && err == -ENFILE);
    if (more != NULL)
        wm_window_close(more);
    CHECK(wm_choose(NULL, 1, WM_CHOOSE_OPEN, "/tmp", "", "") == 0);
    /* The chooser's window came up (portalk's, in the kept slots). */
    static struct wm_window_entry list[160];
    bool shown = false;
    for (int tries = 0; tries < 50 && !shown; tries++) {
        long n = wm_list_windows(list, 160);
        for (long i = 0; i < n; i++)
            shown |= strcmp(list[i].program, "portalk") == 0;
        if (!shown)
            sleep_ms(100);
    }
    CHECK(shown);
    write_file(CHOOSE_STEP "1", "");    /* the kernel test presses Esc */
    struct wm_event e;
    bool got = wait_for(WM_EVENT_CHOSEN, &e, 30000);
    CHECK(got);
    if (got) {
        CHECK(e.choose.request == 1 && e.choose.status == -ECANCELED);
        if (e.choose.status != -ECANCELED)
            printf("wmtest choose-full: the chooser said %s\n", error_name(e.choose.status));
    }
    return failures == 0 ? 0 : 1;
}

/* `wmtest root ACTION ARGUMENT [delete]` (TK5c): ask the desktop for one
 * of the system's root jobs and wait for the person (the kernel test at
 * the keyboard). A second ask while the first is open is -EBUSY at once:
 * one root dialog at a time. After a cancel, asking again at once is
 * -EAGAIN (the desktop's back-off). Action 5 (K539) is a program to run as
 * root, ARGUMENT its whole command line. Exits 0 done, 10 cancelled, 11
 * the job failed, 13 refused by a rule (-EPERM), 12 anything else, 1 a
 * check failed. */
static int root_mode(const char *action_text, const char *argument, bool option)
{
    if (action_text[0] < '1' || action_text[0] > (char)('0' + WM_ROOT_RUN_PROGRAM) ||
        action_text[1] != '\0')
        return 2;
    unsigned action = (unsigned)(action_text[0] - '0');
    /* K488: only the session's desktop names the root dialog's portalk;
     * a program of the person's can't name itself (or anyone). */
    CHECK(login_root_dialog(getpid()) == -EPERM);
    CHECK(login_root_dialog(0) == -EPERM);
    struct wm_window *w = plain_window("wmtest root", 320, 200);
    if (w == NULL)
        return 1;
    struct wm_event e;
    /* After a cancelled dialog wmtest must wait (the back-off, portal.c
     * ROOT_QUIET): both asks are answered -EAGAIN at once, in order, and
     * it asks again a little later. At most 20 s: the kernel test's
     * waits stay well below that. */
    bool shown = false;
    for (int tries = 0; tries < 40 && !shown; tries++) {
        CHECK(wm_ask_root(w, 1, action, argument, option) == 0);
        CHECK(wm_ask_root(w, 2, action, argument, option) == 0);
        if (!wait_for(WM_EVENT_CHOSEN, &e, ANSWER_MS) || e.choose.mode != WM_CHOOSE_ROOT) {
            CHECK(!"an answer to the root ask");
            break;
        }
        if (e.choose.request == 1 && e.choose.status == -EAGAIN) {
            CHECK(wait_for(WM_EVENT_CHOSEN, &e, ANSWER_MS) && e.choose.request == 2 &&
                  e.choose.status == -EAGAIN);
            sleep_ms(500);
            continue;
        }
        /* The dialog is up: the second ask is -EBUSY, one at a time. */
        CHECK(e.choose.request == 2 && e.choose.status == -EBUSY);
        shown = true;
    }
    if (!shown) {
        wm_window_close(w);
        return 1;
    }
    /* No program may close, hide or move the dialog for the person, not
     * even one of theirs (winlist.c; review finding 5). */
    uint32_t dialog = 0;
    for (int tries = 0; tries < 100 && dialog == 0; tries++) {
        static struct wm_window_entry list[64];
        long n = wm_list_windows(list, 64);
        for (long i = 0; i < n; i++)
            if (strcmp(list[i].program, "portalk") == 0)
                dialog = list[i].id;
        if (dialog == 0)
            sleep_ms(50);
    }
    CHECK(dialog != 0);
    if (dialog != 0) {
        CHECK(wm_window_control(dialog, WM_ACTION_CLOSE) == -EPERM);
        CHECK(wm_window_control(dialog, WM_ACTION_MINIMIZE) == -EPERM);
        CHECK(wm_window_control(dialog, WM_ACTION_ACTIVATE) == -EPERM);
    }
    int status = -ETIMEDOUT;
    if (wait_for(WM_EVENT_CHOSEN, &e, 120000)) {
        CHECK(e.choose.request == 1 && e.choose.mode == WM_CHOOSE_ROOT);
        CHECK(e.choose.handle < 0 && e.choose.path[0] == '\0');
        status = e.choose.status;
    }
    printf("wmtest root: the answer is %d\n", status);
    if (status == -ECANCELED) {
        /* Cancelled: asking straight again is refused, without a dialog. */
        CHECK(wm_ask_root(w, 3, action, argument, option) == 0);
        CHECK(wait_for(WM_EVENT_CHOSEN, &e, ANSWER_MS) && e.choose.request == 3 &&
              e.choose.status == -EAGAIN);
    }
    wm_window_close(w);
    if (failures > 0)
        return 1;
    return status == 0 ? 0 : status == -ECANCELED ? 10 : status == -EIO ? 11 :
           status == -EPERM ? 13 : 12;
}

/* `wmtest choose-gone` (K485): ask for one Save in CHOOSE_GONE_DIR, tell
 * the kernel test, and wait to be killed - the program going while its
 * chooser is still asking, maybe just as the person pressed Save. */
#define CHOOSE_GONE_DIR   "/tmp/wmtest-gone"
#define CHOOSE_GONE_STEP  "/tmp/wmtest-gone.step"

static int choose_gone_mode(void)
{
    (void)dir_create(CHOOSE_GONE_DIR);
    struct wm_window *w = plain_window("wmtest gone", 320, 200);
    if (w == NULL)
        return 1;
    CHECK(wm_choose(w, 1, WM_CHOOSE_SAVE, CHOOSE_GONE_DIR, "g.txt", "txt") == 0);
    write_file(CHOOSE_GONE_STEP, "");
    struct wm_event e;
    (void)wait_for(WM_EVENT_CHOSEN, &e, 60000);     /* killed long before */
    wm_window_close(w);
    return 3;
}

static int choose_mode(void)
{
    (void)dir_create(CHOOSE_DIR);
    write_file(CHOOSE_DIR "/a.txt", "alpha");
    write_file(CHOOSE_DIR "/z.png", "not text");
    struct wm_window *w = plain_window("wmtest chooser", 320, 200);
    if (w == NULL)
        return 1;
    struct wm_event e;
    char text[64];

    /* 1. Open: the person (the kernel test) takes the first .txt. The
     * file comes opened for reading, and only reading. */
    if (choose_step(w, 1, WM_CHOOSE_OPEN, CHOOSE_DIR, "", "txt", &e)) {
        CHECK(e.choose.status == 0);
        CHECK(strcmp(e.choose.path, CHOOSE_DIR "/a.txt") == 0);
        CHECK(e.choose.handle >= 0);
        if (e.choose.handle >= 0) {
            long n = file_read(e.choose.handle, text, sizeof text - 1);
            CHECK(n == 5 && memcmp(text, "alpha", 5) == 0);
            CHECK(file_write(e.choose.handle, "x", 1) < 0);
            handle_close(e.choose.handle);
        }
    }

    /* 2. Save: a new file, written and committed. It exists only then. */
    if (choose_step(w, 2, WM_CHOOSE_SAVE, CHOOSE_DIR, "b.txt", "txt", &e)) {
        CHECK(e.choose.status == 0);
        CHECK(strcmp(e.choose.path, CHOOSE_DIR "/b.txt") == 0);
        CHECK(e.choose.handle >= 0);
        if (e.choose.handle >= 0) {
            CHECK(file_write(e.choose.handle, "beta", 4) == 4);
            CHECK(!exists(CHOOSE_DIR "/b.txt"));
            handle_close(e.choose.handle);  /* closed first (wm.h) */
            CHECK(wm_save_finish(2, true) == 0);
            CHECK(wait_for(WM_EVENT_SAVED, &e, ANSWER_MS) && e.choose.request == 2 &&
                  e.choose.status == 0);
            CHECK(read_text(CHOOSE_DIR "/b.txt", text, sizeof text) &&
                  strcmp(text, "beta") == 0);
        }
    }

    /* 3. Save, then dropped: nothing is left behind. */
    if (choose_step(w, 3, WM_CHOOSE_SAVE, CHOOSE_DIR, "c.txt", "txt", &e)) {
        CHECK(e.choose.status == 0 && e.choose.handle >= 0);
        int h = e.choose.handle;
        if (h >= 0)
            CHECK(file_write(h, "gamma", 5) == 5);
        if (h >= 0)
            handle_close(h);
        CHECK(wm_save_finish(3, false) == 0);
        CHECK(wait_for(WM_EVENT_SAVED, &e, ANSWER_MS) && e.choose.request == 3 &&
              e.choose.status == -ECANCELED);
        CHECK(wm_save_finish(3, true) == -EINVAL);  /* finished already */
        CHECK(!exists(CHOOSE_DIR "/c.txt"));
    }

    /* 4. Cancel (Esc): -ECANCELED and no handle. */
    if (choose_step(w, 4, WM_CHOOSE_OPEN, CHOOSE_DIR, "", "", &e)) {
        CHECK(e.choose.status == -ECANCELED);
        CHECK(e.choose.handle < 0);
    }

    /* The folder holds a.txt, b.txt and z.png: no temporary file stayed. */
    int dir = file_open(CHOOSE_DIR, FILE_READ | FILE_DIRECTORY);
    CHECK(dir >= 0);
    int count = 0;
    struct file_entry entry;
    while (dir >= 0 && dir_read(dir, &entry) == 1) {
        count++;
        CHECK(strcmp(entry.name, "a.txt") == 0 || strcmp(entry.name, "b.txt") == 0 ||
              strcmp(entry.name, "z.png") == 0);
    }
    if (dir >= 0)
        handle_close(dir);
    CHECK(count == 3);

    /* 5. The portal dies while the program writes: the file can't be put
     * in place any more, and the program is told (SAVED -EPIPE) without
     * asking; finishing afterwards is refused. */
    if (choose_step(w, 5, WM_CHOOSE_SAVE, CHOOSE_DIR, "d.txt", "txt", &e)) {
        CHECK(e.choose.status == 0 && e.choose.handle >= 0);
        int h = e.choose.handle;
        /* We may not kill the portal (not our child): the kernel test does. */
        CHECK(kill_blocked());
        write_file(CHOOSE_STEP "kill", "");
        CHECK(wait_for(WM_EVENT_SAVED, &e, ANSWER_MS) && e.choose.request == 5 &&
              e.choose.status == -EPIPE);
        CHECK(wm_save_finish(5, true) == -EINVAL);
        if (h >= 0)
            handle_close(h);
        CHECK(!exists(CHOOSE_DIR "/d.txt"));
    }

    /* Everything goes (the killed portal's temporary file too). */
    dir = file_open(CHOOSE_DIR, FILE_READ | FILE_DIRECTORY);
    char gone[FILE_PATH_MAX];
    while (dir >= 0 && dir_read(dir, &entry) == 1) {
        snprintf(gone, sizeof gone, CHOOSE_DIR "/%s", entry.name);
        file_delete(gone);
    }
    if (dir >= 0)
        handle_close(dir);
    CHECK(dir_delete(CHOOSE_DIR) == 0);     /* (a folder: file_delete left it, K654) */
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

/* ------------------------------------------------ the on-screen keyboard -- */

#define KEYS_TARGET_FILE "/tmp/vk.target"   /* keys-target's window id     */
#define KEYS_LOG_FILE    "/tmp/vk.keys"     /* what it got, a line each    */
#define KEYS_DONE_FILE   "/tmp/vk.done"     /* the kernel test is finished */

static void append_line(const char *path, const char *line)
{
    int f = file_open(path, FILE_WRITE | FILE_CREATE | FILE_APPEND);
    CHECK(f >= 0);
    if (f >= 0) {
        CHECK(file_write(f, line, strlen(line)) == (long)strlen(line));
        handle_close(f);
    }
}

/* A window that takes the keys and writes each one down as "key KEY
 * ACTION CODEPOINT ORIGIN", and "focus 0/1" when that changes. `name`
 * NULL: the kernel test's usual files; else NAME.up, .keys and .done. */
static int keys_target_mode(const char *name)
{
    char up[128], log[128], done[128];
    if (name == NULL) {
        strlcpy(up, KEYS_TARGET_FILE, sizeof up);
        strlcpy(log, KEYS_LOG_FILE, sizeof log);
        strlcpy(done, KEYS_DONE_FILE, sizeof done);
    } else if (snprintf(up, sizeof up, "%s.up", name) >= (int)sizeof up ||
               snprintf(log, sizeof log, "%s.keys", name) >= (int)sizeof log ||
               snprintf(done, sizeof done, "%s.done", name) >= (int)sizeof done) {
        printf("wmtest keys-target: name too long\n");
        return 1;
    }
    struct wm_window *w = plain_window("wmtest keys target", 480, 300);
    if (w == NULL)
        return 1;
    char text[64];
    snprintf(text, sizeof text, "%u", wm_window_id(w));
    write_file(up, text);
    uint64_t deadline = uptime_ms() + 240000;
    while (!exists(done) && uptime_ms() < deadline) {
        struct wm_event e;
        if (wm_wait_event(&e, 100) != 1)
            continue;
        if (e.type == WM_EVENT_KEY) {
            snprintf(text, sizeof text, "key %u %u %u %u\n", (unsigned)e.input.key,
                     (unsigned)e.input.action, (unsigned)e.input.codepoint,
                     (unsigned)e.input_origin);
            append_line(log, text);
        } else if (e.type == WM_EVENT_FOCUS) {
            append_line(log, e.on ? "focus 1\n" : "focus 0\n");
        } else if (e.type == WM_EVENT_RESIZE) {
            gfx_clear(wm_window_surface(w), gfx_rgb(0x30, 0x60, 0x90));
            wm_window_present(w, NULL, 0);
        } else if (e.type == WM_EVENT_GONE) {
            break;
        }
    }
    CHECK(exists(done));
    wm_window_close(w);
    return failures > 0;
}

#define KEYS_START_UP "/tmp/vk.start.up"    /* keys-start's window is open */

/* Ask the desktop for the on-screen keyboard, docked: as Settings does,
 * from our window right after the person pressed a key in it (the
 * kernel test taps one once KEYS_START_UP is there) - or, `now`, at once
 * from the background, which the desktop must refuse. */
static int keys_start_mode(bool now)
{
    CHECK(wm_keyboard_start(3) == -EINVAL);
    if (now) {
        int r = wm_keyboard_start(WM_KEYBOARD_DOCKED);
        printf("wmtest keys-start now: %s\n", r == 0 ? "sent" : error_name(r));
        return r == 0 ? (failures > 0) : 4;
    }
    struct wm_window *w = plain_window("wmtest keys start", 300, 160);
    if (w == NULL)
        return 1;
    write_file(KEYS_START_UP, "up");
    bool asked = false;
    uint64_t deadline = uptime_ms() + 20000;
    while (!asked && uptime_ms() < deadline) {
        struct wm_event e;
        if (wm_wait_event(&e, 100) != 1)
            continue;
        if (e.type == WM_EVENT_KEY && e.input.action == KEY_ACTION_PRESS &&
            e.input_origin == 0) {
            CHECK(wm_keyboard_start(WM_KEYBOARD_DOCKED) == 0);
            asked = true;
        }
    }
    CHECK(asked);
    wm_window_close(w);
    return failures > 0;
}

/* Not the keyboard: a no-focus window is refused us (-EPERM: only the
 * genuine keyboard may have one), and keys sent through a plain window
 * of ours, and the dock asked for, must be refused with "not the
 * keyboard" (WM_EVENT_KEY_TARGET), the window keeping no dock. Exit 0:
 * all so; 3: no window could be opened at all (an agent can't reach the
 * desktop; the kernel test says which it expects). */
/*
 * `wmtest move-body` (K786, WM_MOVE_START; src/proc/desktop_dnd_test.c):
 * a window in MOVE_BODY_COLOR asks to be moved with no press at all
 * (ignored: the test sees it stay), says it is ready, and on the
 * person's press in it asks again - then the desktop moves it with the
 * test's pointer, and the window gets the button's release at once
 * (buttons 0) and no pointer events of the drag after it. Stays until
 * the test's done file appears.
 */
#define MOVE_BODY_READY "/tmp/wmtest-move.ready"
#define MOVE_BODY_DONE  "/tmp/wmtest-move.done"
static int move_body_mode(void)
{
    int err = 0;
    struct wm_window *w = wm_window_open("wmtest move", 240, 160, WM_FLAG_RESIZABLE, "app", &err);
    CHECK(w != NULL);
    if (w == NULL)
        return 1;
    gfx_clear(wm_window_surface(w), gfx_rgb(0x12, 0xAB, 0x34));
    CHECK(wm_window_present(w, NULL, 0) == 0);
    sleep_ms(300);
    CHECK(wm_window_move_start(w) == 0);       /* no press: the desktop ignores it */
    CHECK(wm_window_move_start(NULL) == -EINVAL);
    write_file(MOVE_BODY_READY, "ready");
    bool pressed = false, released = false;
    uint32_t after = 0;                         /* pointer events after the release */
    uint64_t deadline = uptime_ms() + 30000;
    while (uptime_ms() < deadline && !exists(MOVE_BODY_DONE)) {
        struct wm_event e;
        if (wm_wait_event(&e, 100) != 1 || e.type != WM_EVENT_POINTER || e.window != w)
            continue;
        const struct input_event *in = &e.input;
        if (!pressed && (in->changed & BUTTON_LEFT) && (in->buttons & BUTTON_LEFT)) {
            pressed = true;
            CHECK(wm_window_move_start(w) == 0);
        } else if (pressed && !released && !(in->buttons & BUTTON_LEFT)) {
            released = true;
        } else if (released && in->buttons != 0) {
            after++;                            /* the drag's moves are not ours */
        }
    }
    CHECK(pressed);
    CHECK(released);
    CHECK(after == 0);
    if (!pressed || !released || after != 0)
        printf("wmtest move-body: pressed %d, released %d, %u events after\n", pressed,
               released, after);
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

static int keys_stranger_mode(void)
{
    int err = 0;
    struct wm_window *w = wm_window_open("wmtest keys stranger", 200, 120, WM_FLAG_NO_FOCUS,
                                         "app", &err);
    if (w != NULL) {
        printf("wmtest keys-stranger: a no-focus window was given to a stranger\n");
        CHECK(false);
        wm_window_close(w);
        return 1;
    }
    printf("wmtest keys-stranger: no-focus window refused: %s\n", error_name(err));
    if (err != -EPERM)
        return 3;                       /* not even connected (an agent) */
    w = wm_window_open("wmtest keys stranger", 200, 120, 0, "app", &err);
    if (w == NULL) {
        printf("wmtest keys-stranger: no window: %s\n", error_name(err));
        return 1;
    }
    gfx_clear(wm_window_surface(w), gfx_rgb(0x90, 0x30, 0x30));
    CHECK(wm_window_present(w, NULL, 0) == 0);
    write_file(KEYS_TARGET_FILE ".stranger", "up");
    int refusals = 0, docks = 0, keys = 0;
    CHECK(wm_key_send(w, KEY_Q, KEY_ACTION_PRESS) == 0);
    CHECK(wm_key_send(w, KEY_Q, KEY_ACTION_RELEASE) == 0);
    CHECK(wm_window_dock(w, 200) == 0);
    uint64_t deadline = uptime_ms() + 6000;
    while (uptime_ms() < deadline && !exists(KEYS_DONE_FILE ".stranger")) {
        struct wm_event e;
        if (wm_wait_event(&e, 100) != 1)
            continue;
        if (e.type == WM_EVENT_KEY_TARGET) {
            CHECK(e.keys.reason == WM_KEYS_NOT_KEYBOARD);
            CHECK(e.keys.dock_height == 0);
            CHECK(strstr(e.keys.text, "Virtual Keyboard") != NULL);
            if (e.keys.reason == WM_KEYS_NOT_KEYBOARD)
                refusals++;
            docks += e.keys.dock_height != 0;
        } else if (e.type == WM_EVENT_KEY) {
            keys++;                     /* its own refused sends never come back */
        }
    }
    printf("wmtest keys-stranger: %d refusals, %d docks, %d keys\n", refusals, docks, keys);
    CHECK(refusals >= 1);
    CHECK(docks == 0);
    CHECK(keys == 0);
    wm_window_close(w);
    return failures > 0;
}

/* The Magnifier's lens asked for by a program that isn't the system's
 * Magnifier: the desktop answers with the rule, and shows nothing. */
/*
 * `wmtest islands` (K1310 step 2, LIVE ISLANDS; src/proc/desktop_dnd_test.c):
 * the library's own refusals first (an id past the limit, no title, a
 * second button without a first, a text too long); then a reminder
 * island (id 0, ongoing, button "Go") - ready; on the test's word it is
 * changed in place (its line), updated; then the person's press on Go
 * must come back as BUTTON 0 and then ENDED (a button ends a reminder);
 * then a busy progress island (id 1), second - and the program waits to
 * be killed: its island must go with it.
 */
#define ISLAND_READY   "/tmp/wmtest-island.ready"
#define ISLAND_UPDATE  "/tmp/wmtest-island.update"
#define ISLAND_UPDATED "/tmp/wmtest-island.updated"
#define ISLAND_PRESSED "/tmp/wmtest-island.pressed"
#define ISLAND_SECOND  "/tmp/wmtest-island.second"

/* Wait for one island event (any id), at most `ms`; false: none. */
static bool island_event(struct wm_island_event *out, uint64_t ms)
{
    uint64_t deadline = uptime_ms() + ms;
    while (uptime_ms() < deadline) {
        struct wm_event e;
        int r = wm_wait_event(&e, 100);
        if (r < 0)
            return false;
        if (r == 1 && e.type == WM_EVENT_ISLAND) {
            *out = e.island;
            return true;
        }
    }
    return false;
}

static int islands_mode(void)
{
    struct wm_island bad = { .kind = WM_ISLAND_MESSAGE, .title = "x" };
    struct wm_island_set m;
    uint32_t rule = 0;
    CHECK(wm_island_set(WM_ISLANDS_PER_PROGRAM, &bad) == -EINVAL);
    bad.title = "";
    CHECK(wm_island_build(0, &bad, &m, &rule) == -EINVAL && rule == WM_ISLAND_RULE_TITLE);
    bad.title = "x";
    bad.buttons[1] = "Second";
    CHECK(wm_island_build(0, &bad, &m, &rule) == -EINVAL && rule == WM_ISLAND_RULE_BUTTONS);
    bad.buttons[1] = NULL;
    bad.buttons[0] = "A label far longer than a button may hold";
    CHECK(wm_island_build(0, &bad, &m, &rule) == -E2BIG);
    CHECK(wm_island_clear(0) == 0);             /* none: nothing sent, no desktop needed */

    struct wm_island r = {
        .kind = WM_ISLAND_REMINDER, .flags = WM_ISLAND_ONGOING, .title = "Island test",
        .body = "Press Go", .icon = "calendar", .buttons = { "Go", NULL },
    };
    int err = wm_island_set(0, &r);
    CHECK(err == 0);
    if (err < 0) {
        printf("wmtest islands: not shown: %s\n", error_name(err));
        return 1;
    }
    struct wm_island_event ev;
    if (island_event(&ev, 500)) {               /* nothing may come back yet */
        printf("wmtest islands: unexpected event %u (rule %u)\n", ev.what, ev.rule);
        CHECK(false);
    }
    write_file(ISLAND_READY, "ready");
    uint64_t deadline = uptime_ms() + 30000;
    while (!exists(ISLAND_UPDATE) && uptime_ms() < deadline)
        sleep_ms(50);
    r.body = "Updated in place";
    CHECK(wm_island_set(0, &r) == 0);
    write_file(ISLAND_UPDATED, "updated");

    bool pressed = false, ended = false;
    while (!ended && island_event(&ev, 30000)) {
        if (ev.id == 0 && ev.what == WM_ISLAND_EV_BUTTON && ev.button == 0 && !pressed)
            pressed = true;
        else if (ev.id == 0 && ev.what == WM_ISLAND_EV_ENDED && pressed)
            ended = true;
        else {
            printf("wmtest islands: event %u for %u (button %u)\n", ev.what, ev.id, ev.button);
            CHECK(false);
            break;
        }
    }
    CHECK(pressed);
    CHECK(ended);
    write_file(ISLAND_PRESSED, pressed && ended && failures == 0 ? "ok" : "failed");

    struct wm_island p = {
        .kind = WM_ISLAND_PROGRESS, .flags = WM_ISLAND_ONGOING, .progress = WM_ISLAND_BUSY,
        .title = "Island test working",
    };
    CHECK(wm_island_set(1, &p) == 0);

    /* K1310 L3: an event about an earlier life of an id is not ours.
     * Five new islands in the window (1 above, 2, 3, 3 again, 2 again):
     * the fifth is refused, and that REFUSED waits unread while the
     * window passes; then id 2 is cleared and set anew (a new
     * generation, shown). The old REFUSED must not reach us. */
    struct wm_island q = {
        .kind = WM_ISLAND_PROGRESS, .flags = WM_ISLAND_ONGOING, .progress = 10,
        .title = "Island test gens",
    };
    CHECK(wm_island_set(2, &q) == 0);
    CHECK(wm_island_set(3, &q) == 0);
    CHECK(wm_island_clear(3) == 0);
    CHECK(wm_island_set(3, &q) == 0);
    CHECK(wm_island_clear(2) == 0);
    CHECK(wm_island_set(2, &q) == 0);           /* the fifth: refused (unread) */
    sleep_ms(WM_ISLAND_NEW_WINDOW_MS + 500);
    CHECK(wm_island_clear(2) == 0);
    CHECK(wm_island_set(2, &q) == 0);           /* a new life: shown */
    uint64_t until = uptime_ms() + 1500;
    while (uptime_ms() < until) {
        if (island_event(&ev, 100) && ev.id == 2) {
            printf("wmtest islands: an old life's event %u (rule %u) for 2\n", ev.what,
                   ev.rule);
            CHECK(false);
        }
    }
    CHECK(wm_island_clear(2) == 0);
    CHECK(wm_island_clear(3) == 0);
    write_file(ISLAND_SECOND, failures == 0 ? "second" : "failed");
    deadline = uptime_ms() + 60000;             /* the test kills us long before */
    while (uptime_ms() < deadline)
        (void)island_event(&ev, 1000);
    return 1;
}

/*
 * `wmtest media` (K1310 step 3, MEDIA SESSIONS; src/proc/
 * desktop_dnd_test.c): the library refuses what the desktop would (no
 * title, a bad state, a position past the length, art before a session)
 * and fits a long or broken title; then a playing track with previous,
 * play/pause and next and a 64 x 64 cover - ready. The person's press on
 * the island's Next must come back as NEXT from the island: the track
 * moves to the second (next "ok"); then their play/pause key as
 * PLAY_PAUSE from the key: paused (key "ok"). Any other event fails. Then
 * it waits to be killed: the island must go with it.
 */
#define MEDIA_READY "/tmp/wmtest-media.ready"
#define MEDIA_NEXT  "/tmp/wmtest-media.next"
#define MEDIA_KEY   "/tmp/wmtest-media.key"

static bool media_event(struct wm_media_event *out, uint64_t ms)
{
    uint64_t deadline = uptime_ms() + ms;
    while (uptime_ms() < deadline) {
        struct wm_event e;
        int r = wm_wait_event(&e, 100);
        if (r < 0)
            return false;
        if (r == 1 && e.type == WM_EVENT_MEDIA) {
            *out = e.media;
            return true;
        }
    }
    return false;
}

static int media_mode(void)
{
    struct wm_media_set m;
    uint32_t rule = 0;
    struct wm_media bad = { .state = WM_MEDIA_PLAYING, .title = "" };
    CHECK(wm_media_build(&bad, &m, &rule) == -EINVAL && rule == WM_MEDIA_RULE_TITLE);
    bad.title = "x";
    bad.state = 7;
    CHECK(wm_media_build(&bad, &m, &rule) == -EINVAL && rule == WM_MEDIA_RULE_STATE);
    bad.state = WM_MEDIA_PAUSED;
    bad.length_ms = 1000;
    bad.position_ms = 1001;
    CHECK(wm_media_build(&bad, &m, &rule) == -EINVAL && rule == WM_MEDIA_RULE_TIME);
    bad.position_ms = 0;
    bad.controls = 0x80;
    CHECK(wm_media_build(&bad, &m, &rule) == -EINVAL && rule == WM_MEDIA_RULE_CONTROLS);
    bad.controls = 0;
    bad.icon = "Not/An/Icon";
    CHECK(wm_media_build(&bad, &m, &rule) < 0);
    bad.icon = NULL;
    /* a title too long, with a newline and a broken letter: fitted */
    bad.title = "A title\nwith \xC3 far more letters than its field could ever hold, really";
    CHECK(wm_media_build(&bad, &m, &rule) == 0 && rule == WM_MEDIA_RULE_NONE &&
          strlen(m.title) < sizeof m.title && strchr(m.title, '\n') == NULL);
    uint32_t pixel = 0xFF336699u;
    CHECK(wm_media_art(1, &pixel, 1, 1, 1) == -ENOENT);         /* no session yet */
    CHECK(wm_media_art(1, &pixel, 0, 1, 1) == -EINVAL);
    CHECK(wm_media_clear() == 0);               /* none: nothing sent */

    struct wm_media one = {
        .state = WM_MEDIA_PLAYING, .track = 1, .position_ms = 0, .length_ms = 180000,
        .controls = WM_MEDIA_CAN_PREVIOUS | WM_MEDIA_CAN_PLAY_PAUSE | WM_MEDIA_CAN_NEXT,
        .title = "Media test", .artist = "wmtest", .icon = "music",
    };
    int err = wm_media_set(&one);
    CHECK(err == 0);
    if (err < 0) {
        printf("wmtest media: not shown: %s\n", error_name(err));
        return 1;
    }
    static uint32_t cover[64 * 64];
    for (int i = 0; i < 64 * 64; i++)
        cover[i] = 0xFF000000u | (uint32_t)((i / 64) * 3) << 16 | 0x40u << 8 | 0xA0u;
    CHECK(wm_media_art(1, cover, 64, 64, 64) == 0);
    struct wm_media_event ev;
    if (media_event(&ev, 500)) {                /* nothing may come back yet */
        printf("wmtest media: unexpected event %u (rule %u)\n", ev.what, ev.rule);
        CHECK(false);
    }
    write_file(MEDIA_READY, "ready");

    bool next = false, key = false;
    while (!(next && key) && media_event(&ev, 60000)) {
        if (!next && ev.what == WM_MEDIA_EV_NEXT && ev.origin == WM_MEDIA_FROM_ISLAND) {
            next = true;
            one.track = 2;
            one.title = "Media test two";
            CHECK(wm_media_set(&one) == 0);
            write_file(MEDIA_NEXT, failures == 0 ? "ok" : "failed");
        } else if (next && !key && ev.what == WM_MEDIA_EV_PLAY_PAUSE &&
                   ev.origin == WM_MEDIA_FROM_KEY) {
            key = true;
            one.state = WM_MEDIA_PAUSED;
            one.position_ms = 4000;
            CHECK(wm_media_set(&one) == 0);
            write_file(MEDIA_KEY, failures == 0 ? "ok" : "failed");
        } else {
            printf("wmtest media: event %u from %u (rule %u, error %d)\n", ev.what, ev.origin,
                   ev.rule, ev.error);
            CHECK(false);
            break;
        }
    }
    if (!next)
        write_file(MEDIA_NEXT, "failed");
    if (!key)
        write_file(MEDIA_KEY, "failed");
    uint64_t deadline = uptime_ms() + 60000;    /* the test kills us long before */
    while (uptime_ms() < deadline)
        (void)media_event(&ev, 1000);
    return 1;
}

static int mag_stranger_mode(void)
{
    int err = 0;
    struct wm_window *w = wm_window_open("wmtest mag stranger", 200, 120, 0, "app", &err);
    if (w == NULL) {
        printf("wmtest mag-stranger: no window: %s\n", error_name(err));
        return 3;                       /* not even connected (an agent) */
    }
    gfx_clear(wm_window_surface(w), gfx_rgb(0x30, 0x30, 0x90));
    CHECK(wm_window_present(w, NULL, 0) == 0);
    CHECK(wm_magnify(1, 400, 250, 400) == 0);
    CHECK(wm_magnify(1, 99, 250, 400) == -EINVAL);  /* the library holds the range too */
    int answers = 0;
    uint64_t deadline = uptime_ms() + 6000;
    while (uptime_ms() < deadline && answers == 0) {
        struct wm_event e;
        if (wm_wait_event(&e, 100) != 1 || e.type != WM_EVENT_MAGNIFIER)
            continue;
        answers++;
        printf("wmtest mag-stranger: on %u, reason %u: %s\n", (unsigned)e.magnifier.on,
               (unsigned)e.magnifier.reason, e.magnifier.text);
        CHECK(e.magnifier.on == 0);
        CHECK(e.magnifier.reason == WM_MAG_NOT_MAGNIFIER);
        CHECK(strstr(e.magnifier.text, "Magnifier") != NULL);
    }
    CHECK(answers == 1);
    wm_window_close(w);
    return failures > 0;
}

/* A snip asked for by a program that isn't the system's Snip: the
 * desktop answers with the rule, and no capture screen comes. */
static int snip_stranger_mode(void)
{
    int err = 0;
    struct wm_window *w = wm_window_open("wmtest snip stranger", 200, 120, 0, "app", &err);
    if (w == NULL) {
        printf("wmtest snip-stranger: no window: %s\n", error_name(err));
        return 3;                       /* not even connected (an agent) */
    }
    gfx_clear(wm_window_surface(w), gfx_rgb(0x30, 0x90, 0x30));
    CHECK(wm_window_present(w, NULL, 0) == 0);
    CHECK(wm_snip(WM_SNIP_RECTANGLE, 0) == 0);
    CHECK(wm_snip(WM_SNIP_MODE_COUNT, 0) == -EINVAL);   /* the library holds the range */
    CHECK(wm_snip(WM_SNIP_RECTANGLE, WM_SNIP_DELAY_MAX + 1) == -EINVAL);
    int answers = 0;
    uint64_t deadline = uptime_ms() + 6000;
    while (uptime_ms() < deadline && answers == 0) {
        struct wm_event e;
        if (wm_wait_event(&e, 100) != 1 || e.type != WM_EVENT_SNIP)
            continue;
        answers++;
        printf("wmtest snip-stranger: result %u: %s\n", (unsigned)e.snip.result, e.snip.text);
        CHECK(e.snip.result == WM_SNIP_NOT_SNIP);
        CHECK(e.snip.pixels == NULL && e.snip.width == 0);
        CHECK(strstr(e.snip.text, "Snip") != NULL);
    }
    CHECK(answers == 1);
    wm_window_close(w);
    return failures > 0;
}

/* The on-screen keyboard's window minimized or restored, as the
 * person's taskbar would (WM_WINDOW_ACTION; the same account may). */
static int keys_show_mode(const char *how)
{
    bool minimize = strcmp(how, "minimize") == 0;
    if (!minimize && strcmp(how, "restore") != 0)
        return 2;
    static struct wm_window_entry list[64];
    int n = wm_list_windows(list, 64);
    CHECK(n > 0);
    for (int i = 0; i < n; i++)
        if (strcmp(list[i].program, "vkeyboard") == 0) {
            int r = wm_window_control(list[i].id, minimize ? WM_ACTION_MINIMIZE
                                                           : WM_ACTION_RESTORE);
            CHECK(r == 0);
            return failures > 0;
        }
    printf("wmtest keys-show: no keyboard window\n");
    return 1;
}

/* A window as big as the desktop allows: its contents' height, written
 * to `path` (the docked keyboard's strip is not in the work area). */
static int keys_fit_mode(const char *path)
{
    struct wm_window *w = plain_window("wmtest keys fit", 4096, 4096);
    if (w == NULL)
        return 1;
    char text[32];
    snprintf(text, sizeof text, "%d", (int)wm_window_surface(w)->height);
    write_file(path, text);
    wm_window_close(w);
    return failures > 0;
}

/* ------------------------------------------- audit 15: the trust gates -- */

/* `wmtest agent-desktop` - run FOR AN AGENT, with the desktop's port as
 * its handle 0 (a person's program could hand one over; the kernel test
 * does: src/proc/desktop_gates_test.c). The desktop allows what is
 * labelled for agents (a hello) and refuses the rest per request: a
 * window (-EACCES), an action on the person's window (ID: -EACCES,
 * and it never got a close), the window list (no entry comes), the lock
 * (the kernel test reads the desktop's log). Exit 0 if all held. */
static int agent_desktop_mode(const char *target_id)
{
    server = 0;                         /* the port we were given */
    events = port_create();
    CHECK(events >= 0);
    if (events < 0)
        return 1;
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    struct wm_hello hello = { { WM_HELLO, 0 }, WM_PROTOCOL_VERSION, 0 };
    CHECK(port_send(server, &hello, sizeof hello, events, RIGHT_SEND) == 0);
    CHECK(expect(WM_EV_WELCOME, data, &info, ANSWER_MS) == sizeof(struct wm_ev_welcome));
    /* A window: refused with -EACCES, said at once. */
    struct wm_create c;
    memset(&c, 0, sizeof c);
    c.header.type = WM_CREATE;
    c.request = 77;
    c.width = 200;
    c.height = 100;
    snprintf(c.title, sizeof c.title, "Agent window");
    send(&c, sizeof c);
    uint64_t deadline = uptime_ms() + ANSWER_MS;
    bool refused = false, created = false;
    while (!refused && !created && uptime_ms() < deadline) {
        long n = receive(data, &info, deadline - uptime_ms());
        if (n <= 0)
            break;
        const struct wm_header *h = (const void *)data;
        if (info.handle >= 0)
            handle_close(info.handle);
        if (h->type == WM_EV_CREATED)
            created = true;
        if (h->type == WM_EV_FAILED && n >= (long)sizeof(struct wm_ev_failed)) {
            const struct wm_ev_failed *f = (const void *)data;
            refused = f->request == 77 && f->error == -EACCES;
        }
    }
    CHECK(refused && !created);
    /* The person's window (its id from the kernel test: an agent reads
     * no file without a grant): no close, no minimize. */
    uint32_t target = 0;
    for (const char *t = target_id; *t >= '0' && *t <= '9'; t++)
        target = target * 10 + (uint32_t)(*t - '0');
    CHECK(target != 0);
    struct wm_window_action act = { { WM_WINDOW_ACTION, target }, WM_ACTION_CLOSE, 5 };
    send(&act, sizeof act);
    long n = expect(WM_EV_ACTION_DONE, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_action_done));
    if (n == sizeof(struct wm_ev_action_done))
        CHECK(((const struct wm_ev_action_done *)data)->error == -EACCES);
    act.action = WM_ACTION_MINIMIZE;
    act.request = 6;
    send(&act, sizeof act);
    n = expect(WM_EV_ACTION_DONE, data, &info, ANSWER_MS);
    CHECK(n == sizeof(struct wm_ev_action_done) &&
          ((const struct wm_ev_action_done *)data)->error == -EACCES);
    /* The window list: nothing of the person's. */
    struct wm_list_windows list = { { WM_LIST_WINDOWS, 0 }, 9, 0 };
    send(&list, sizeof list);
    CHECK(expect(WM_EV_WINDOW, data, &info, 800) == 0);
    /* The lock: refused (the log says so). */
    struct wm_header lock = { WM_LOCK, 0 };
    send(&lock, sizeof lock);
    sleep_ms(300);
    return failures == 0 ? 0 : 1;
}

/* `wmtest lock-now`: Settings' Lock Now from a program the person isn't
 * using (no window at all). `wmtest lock-ask`: from our window, right
 * after the person's key press in it - and once more at once. The kernel
 * test reads which the desktop took from its log. */
#define LOCK_UP "/tmp/wmtest-lock.up"
static int lock_mode(bool ask)
{
    if (!ask) {
        CHECK(wm_lock_screen() == 0);
        sleep_ms(200);
        return failures == 0 ? 0 : 1;
    }
    struct wm_window *w = plain_window("wmtest lock", 240, 140);
    if (w == NULL)
        return 1;
    write_file(LOCK_UP, "");
    struct wm_event e;
    bool pressed = false;
    uint64_t deadline = uptime_ms() + 20000;
    while (!pressed && uptime_ms() < deadline)
        if (wm_wait_event(&e, deadline - uptime_ms()) == 1 && e.type == WM_EVENT_KEY &&
            e.input.action == KEY_ACTION_PRESS)
            pressed = true;
    CHECK(pressed);
    CHECK(wm_lock_screen() == 0);
    CHECK(wm_lock_screen() == 0);           /* again at once: refused */
    sleep_ms(300);
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

/* `wmtest hello-hold N`: one connection, by hand, kept until
 * /tmp/wmtest-hold.done; writes /tmp/wmtest-hold.N with 0 (welcome) or the
 * refusal's error. `wmtest hello-lib`: the same through wm_connect,
 * writing its result - a refusal must come at once, not after the
 * library's time-out. */
#define HOLD_FILE "/tmp/wmtest-hold."
#define HOLD_DONE "/tmp/wmtest-hold.done"
static int hello_hold_mode(const char *n)
{
    server = port_lookup(WM_PORT_NAME);
    events = port_create();
    CHECK(server >= 0 && events >= 0);
    if (server < 0 || events < 0)
        return 1;
    _Alignas(8) uint8_t data[PORT_MESSAGE_MAX];
    struct port_message_info info;
    struct wm_hello hello = { { WM_HELLO, 0 }, WM_PROTOCOL_VERSION, 0 };
    CHECK(port_send(server, &hello, sizeof hello, events, RIGHT_SEND) == 0);
    int result = -ETIMEDOUT;
    uint64_t deadline = uptime_ms() + ANSWER_MS;
    while (result == -ETIMEDOUT && uptime_ms() < deadline) {
        long got = receive(data, &info, deadline - uptime_ms());
        if (got <= 0)
            break;
        if (info.handle >= 0)
            handle_close(info.handle);
        const struct wm_header *h = (const void *)data;
        if (h->type == WM_EV_WELCOME)
            result = 0;
        else if (h->type == WM_EV_FAILED && got >= (long)sizeof(struct wm_ev_failed))
            result = ((const struct wm_ev_failed *)data)->error;
    }
    char path[48], text[16];
    snprintf(path, sizeof path, HOLD_FILE "%s", n);
    snprintf(text, sizeof text, "%d", result);
    write_file(path, text);
    for (int i = 0; i < 1200 && !exists(HOLD_DONE); i++)
        sleep_ms(50);
    return 0;
}

static int hello_lib_mode(void)
{
    uint64_t start = uptime_ms();
    int r = wm_connect();
    uint64_t took = uptime_ms() - start;
    char text[32];
    snprintf(text, sizeof text, "%d %lu", r, (unsigned long)took);
    write_file(HOLD_FILE "lib", text);
    return 0;
}

/* `wmtest late-create`: a window, then a second WM_CREATE sent behind the
 * library's back - as a create whose answer came after the library had
 * given up (its time-out). The library, not waiting for it, must close
 * the window the desktop made: we have one window, not two. */
static int late_create_mode(void)
{
    struct wm_window *w = plain_window("wmtest late", 200, 120);
    if (w == NULL)
        return 1;
    int desk = port_lookup(WM_PORT_NAME);
    CHECK(desk >= 0);
    struct wm_create c;
    memset(&c, 0, sizeof c);
    c.header.type = WM_CREATE;
    c.request = 0x7FFF0001u;            /* no request of the library's */
    c.width = 150;
    c.height = 90;
    snprintf(c.title, sizeof c.title, "wmtest orphan");
    CHECK(port_send(desk, &c, sizeof c, NO_HANDLE, 0) == 0);
    handle_close(desk);
    struct wm_event e;
    uint64_t deadline = uptime_ms() + 1500;
    while (uptime_ms() < deadline)
        (void)wm_wait_event(&e, deadline - uptime_ms());
    static struct wm_window_entry list[64];
    long n = wm_list_windows(list, 64);
    int mine = 0, orphans = 0;
    for (long i = 0; i < n; i++)
        if (list[i].pid == getpid()) {
            mine++;
            orphans += strcmp(list[i].title, "wmtest orphan") == 0;
        }
    printf("wmtest late-create: %d window(s) of ours, %d orphan(s)\n", mine, orphans);
    CHECK(mine == 1 && orphans == 0);
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

/* `wmtest choose-guarded`: the file chooser up for us; then, as any
 * program of the person could, we try to close and hide its window (the
 * person's to answer: -EPERM) and bring it forward (allowed). The kernel
 * test then cancels it (Esc). */
static int choose_guarded_mode(void)
{
    struct wm_window *w = plain_window("wmtest guarded", 240, 140);
    if (w == NULL)
        return 1;
    CHECK(wm_choose(w, 1, WM_CHOOSE_OPEN, "/tmp", "", "") == 0);
    static struct wm_window_entry list[64];
    uint32_t chooser = 0;
    for (int tries = 0; tries < 80 && chooser == 0; tries++) {
        long n = wm_list_windows(list, 64);
        for (long i = 0; i < n; i++)
            if (strcmp(list[i].program, "portalk") == 0)
                chooser = list[i].id;
        if (chooser == 0)
            sleep_ms(100);
    }
    CHECK(chooser != 0);
    if (chooser != 0) {
        int closed = wm_window_control(chooser, WM_ACTION_CLOSE);
        int hidden = wm_window_control(chooser, WM_ACTION_MINIMIZE);
        int raised = wm_window_control(chooser, WM_ACTION_ACTIVATE);
        printf("wmtest choose-guarded: close %d, minimize %d, activate %d\n", closed, hidden,
               raised);
        CHECK(closed == -EPERM && hidden == -EPERM && raised == 0);
    }
    write_file("/tmp/wmtest-choose.step1", "");     /* the kernel test presses Esc */
    struct wm_event e;
    bool got = wait_for(WM_EVENT_CHOSEN, &e, 30000);
    CHECK(got && e.choose.status == -ECANCELED);
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

/* `wmtest busy-keys`: the person holds thirteen keys in our window
 * (A..M), then we read nothing for a while (busy, not hung) while the
 * kernel test turns the wheel over us a few hundred times - our queue and
 * the desktop's backlog for us fill - lets go of A..L and maximizes the
 * window (Super+Up). When we read again we must see the twelve releases
 * (they have places of their own in the backlog) and get the maximized
 * window's buffer (lost with its message, it is sent again once the
 * backlog drains). */
#define BUSY_UP   "/tmp/wmtest-busy.up"
#define BUSY_DEAF "/tmp/wmtest-busy.deaf"
#define BUSY_DONE "/tmp/wmtest-busy.done"
static int busy_keys_mode(void)
{
    int err = 0;
    struct wm_window *w = wm_window_open("wmtest busy", 600, 400, WM_FLAG_RESIZABLE, "app", &err);
    CHECK(w != NULL);
    if (w == NULL)
        return 1;
    gfx_clear(wm_window_surface(w), gfx_rgb(0x30, 0x60, 0x90));
    CHECK(wm_window_present(w, NULL, 0) == 0);
    write_file(BUSY_UP, "");
    struct wm_event e;
    bool m_down = false;
    uint64_t deadline = uptime_ms() + 20000;
    while (!m_down && uptime_ms() < deadline)
        if (wm_wait_event(&e, deadline - uptime_ms()) == 1 && e.type == WM_EVENT_KEY &&
            e.input.action == KEY_ACTION_PRESS && e.input.key == KEY_M)
            m_down = true;
    CHECK(m_down);
    write_file(BUSY_DEAF, "");
    for (int i = 0; i < 200 && !exists(BUSY_DONE); i++)
        sleep_ms(50);                   /* deaf: busy, as a long load */
    sleep_ms(200);
    int releases = 0;
    int32_t width = 0;
    deadline = uptime_ms() + 4000;
    while (uptime_ms() < deadline) {
        if (wm_wait_event(&e, 100) != 1)
            continue;
        if (e.type == WM_EVENT_KEY && e.input.action == KEY_ACTION_RELEASE &&
            e.input.key >= KEY_A && e.input.key <= KEY_L)
            releases++;
        if (e.type == WM_EVENT_RESIZE) {
            width = e.width;
            gfx_clear(wm_window_surface(w), gfx_rgb(0x30, 0x60, 0x90));
            (void)wm_window_present(w, NULL, 0);
        }
    }
    printf("wmtest busy-keys: %d of 12 releases, maximized to width %d\n", releases, (int)width);
    CHECK(releases == 12);
    CHECK(width > 600);
    wm_window_close(w);
    return failures == 0 ? 0 : 1;
}

/* The library's check of the window buffers the desktop sends (audit 15,
 * r2 F9): shared memory smaller than the sizes say is refused before it
 * is mapped, a flip window's buffer must hold both frames. No desktop
 * needed: the check is on memory we make here. */
static int buffer_size_mode(void)
{
    int shm = shm_create(4096);
    if (shm < 0) {
        printf("wmtest buffer-size: shm_create: %d\n", shm);
        return 1;
    }
    int bad = 0;
#define BUFFER_EXPECT(call, want) do { int got_ = (call); if (got_ != (want)) { \
        printf("wmtest buffer-size: %s = %d, expected %d\n", #call, got_, want); bad++; } } while (0)
    BUFFER_EXPECT(wm_buffer_fits(shm, 32, 32, 32, 1), 0);           /* exactly 4096 */
    BUFFER_EXPECT(wm_buffer_fits(shm, 16, 32, 32, 1), 0);           /* stride wider */
    BUFFER_EXPECT(wm_buffer_fits(shm, 32, 33, 32, 1), -EMSGSIZE);   /* a row too many */
    BUFFER_EXPECT(wm_buffer_fits(shm, 32, 32, 33, 1), -EMSGSIZE);
    BUFFER_EXPECT(wm_buffer_fits(shm, 32, 32, 32, 2), -EMSGSIZE);   /* flip: two frames */
    BUFFER_EXPECT(wm_buffer_fits(shm, 32, 16, 32, 2), 0);
    BUFFER_EXPECT(wm_buffer_fits(shm, 4096, 4096, 4096, 1), -EMSGSIZE);
    BUFFER_EXPECT(wm_buffer_fits(shm, 32, 32, 16, 1), -EINVAL);     /* stride < width */
    BUFFER_EXPECT(wm_buffer_fits(shm, 0, 32, 32, 1), -EINVAL);
    BUFFER_EXPECT(wm_buffer_fits(shm, 32, 32, 32, 3), -EINVAL);
    BUFFER_EXPECT(wm_buffer_fits(shm, WM_WINDOW_MAX_SIDE + 1, 1, WM_WINDOW_MAX_SIDE + 1, 1),
                  -EINVAL);
    int port = port_create();
    if (port >= 0) {
        BUFFER_EXPECT(wm_buffer_fits(port, 1, 1, 1, 1) < 0, 1);     /* not shared memory */
        handle_close(port);
    }
#undef BUFFER_EXPECT
    handle_close(shm);
    printf("wmtest buffer-size: %s\n", bad == 0 ? "ok" : "FAILED");
    return bad != 0;
}

int main(int argc, char **argv)
{
    int r;
    if (argc == 2 && strcmp(argv[1], "buffer-size") == 0)
        r = buffer_size_mode();
    else if (argc == 2 && strcmp(argv[1], "raw") == 0)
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
    else if (argc == 2 && strcmp(argv[1], "list-flood") == 0)
        r = list_flood_mode();
    else if (argc == 2 && strcmp(argv[1], "list-flood-raw") == 0)
        r = list_flood_raw_mode();
    else if (argc == 2 && strcmp(argv[1], "title-kept") == 0)
        r = title_kept_mode();
    else if (argc == 2 && strcmp(argv[1], "perm-target") == 0)
        r = perm_target_mode();
    else if (argc == 2 && strcmp(argv[1], "perm-other") == 0)
        r = perm_other_mode();
    else if (argc == 2 && strcmp(argv[1], "dnd-target") == 0)
        r = dnd_target_mode();
    else if (argc == 2 && strcmp(argv[1], "dnd-source") == 0)
        r = dnd_source_mode();
    else if (argc == 2 && strcmp(argv[1], "dnd-raw") == 0)
        r = dnd_raw_mode();
    else if (argc == 2 && strcmp(argv[1], "choose-raw") == 0)
        r = choose_raw_mode();
    else if (argc == 2 && strcmp(argv[1], "choose") == 0)
        r = choose_mode();
    else if (argc == 2 && strcmp(argv[1], "choose-gone") == 0)
        r = choose_gone_mode();
    else if (argc == 2 && strcmp(argv[1], "choose-full") == 0)
        r = choose_full_mode();
    else if (argc == 3 && strcmp(argv[1], "fill") == 0)
        return fill_mode(argv[2], false);
    else if (argc == 3 && strcmp(argv[1], "fill-big") == 0)
        return fill_mode(argv[2], true);
    else if ((argc == 4 || (argc == 5 && strcmp(argv[4], "delete") == 0)) &&
             strcmp(argv[1], "root") == 0)
        return root_mode(argv[2], argv[3], argc == 5);
    else if (argc == 2 && strcmp(argv[1], "keys-target") == 0)
        r = keys_target_mode(NULL);
    else if (argc == 3 && strcmp(argv[1], "keys-target") == 0)
        r = keys_target_mode(argv[2]);
    else if (argc == 2 && strcmp(argv[1], "keys-start") == 0)
        r = keys_start_mode(false);
    else if (argc == 3 && strcmp(argv[1], "keys-start") == 0 && strcmp(argv[2], "now") == 0)
        r = keys_start_mode(true);
    else if (argc == 2 && strcmp(argv[1], "keys-stranger") == 0)
        r = keys_stranger_mode();
    else if (argc == 2 && strcmp(argv[1], "move-body") == 0)
        r = move_body_mode();
    else if (argc == 3 && strcmp(argv[1], "agent-desktop") == 0)
        r = agent_desktop_mode(argv[2]);
    else if (argc == 2 && strcmp(argv[1], "lock-now") == 0)
        r = lock_mode(false);
    else if (argc == 2 && strcmp(argv[1], "lock-ask") == 0)
        r = lock_mode(true);
    else if (argc == 3 && strcmp(argv[1], "hello-hold") == 0)
        r = hello_hold_mode(argv[2]);
    else if (argc == 2 && strcmp(argv[1], "hello-lib") == 0)
        r = hello_lib_mode();
    else if (argc == 2 && strcmp(argv[1], "late-create") == 0)
        r = late_create_mode();
    else if (argc == 2 && strcmp(argv[1], "choose-guarded") == 0)
        r = choose_guarded_mode();
    else if (argc == 2 && strcmp(argv[1], "busy-keys") == 0)
        r = busy_keys_mode();
    else if (argc == 2 && strcmp(argv[1], "islands") == 0)
        r = islands_mode();
    else if (argc == 2 && strcmp(argv[1], "media") == 0)
        r = media_mode();
    else if (argc == 2 && strcmp(argv[1], "mag-stranger") == 0)
        r = mag_stranger_mode();
    else if (argc == 2 && strcmp(argv[1], "snip-stranger") == 0)
        r = snip_stranger_mode();
    else if (argc == 3 && strcmp(argv[1], "keys-fit") == 0)
        return keys_fit_mode(argv[2]);
    else if (argc == 3 && strcmp(argv[1], "keys-show") == 0)
        return keys_show_mode(argv[2]);
    else if (argc == 1)
        r = normal_mode();
    else {
        printf("usage: wmtest [raw | gone | frames | stall | list | victim | list-flood |\n"
               "              list-flood-raw | perm-target | perm-other |\n"
               "              dnd-target | dnd-source | dnd-raw | choose-raw | choose |\n"
               "              choose-gone | choose-full | fill N | fill-big N |\n"
               "              keys-target [NAME] | keys-start [now] | keys-stranger | move-body |\n"
               "              islands | media | mag-stranger | snip-stranger | agent-desktop ID |\n"
               "              lock-now | lock-ask | hello-hold N | hello-lib | late-create |\n"
               "              choose-guarded | busy-keys]\n"
               "       wmtest keys-fit FILE | keys-show minimize|restore\n"
               "       wmtest root ACTION ARGUMENT [delete]\n"
               "       (run by the kernel tests, with the desktop)\n");
        return 2;
    }
    printf("wmtest%s%s: %s\n", argc == 2 ? " " : "", argc == 2 ? argv[1] : "",
           r == 0 ? "passed" : r == 3 ? "no window (exit 3)"
           : r == 4 ? "the desktop couldn't be reached (exit 4)" : "FAILED");
    return r;
}
