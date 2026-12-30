/*
 * desktop_magnifier_test.c - the Magnifier's lens on a real desktop
 * (wm/protocol.h "THE MAGNIFIER", desktop/magnify.c and lens.c, the
 * Magnifier app in user/programs/magnifier).
 *
 * ktuser is logged in and the desktop runs as them. This test is the
 * person: it moves the real pointer, types into the desktop's Run box and
 * presses Super+Esc, and reads the real framebuffer to see the lens.
 *
 *   strangers  `wmtest mag-stranger` - not /bin/magnifier - asks for the
 *              lens: refused "not the Magnifier", and no outline appears
 *              on the screen; the same program as an agent: refused or
 *              not even connected;
 *   the lens   the real Magnifier, started from the Run box, shows the
 *              lens around the pointer: its 2 px outline in the person's
 *              accent colour where lens.c puts it, and not just outside;
 *              moved with the pointer (the old place drawn again without
 *              it);
 *   Super+Esc  takes the lens away at once; the Magnifier keeps running
 *              (its switch shows off - its self-test checks the words);
 *   its end    the lens goes when the program that showed it ends.
 *   the keys   (K792) Super+Alt+Right and Super+Alt+Up resize the outline
 *              on the screen by 50 px; Super+=, Super+- and the number
 *              pad's + step the zoom; Alt+F4 closes the Magnifier and its
 *              settings file holds the new width, height and zoom (so the
 *              app adopted them).
 * The app's own rules (agents can't turn it on, the steps, the settings)
 * are in `magnifier --selftest` (magnifier_test.c); the lens's geometry
 * and drawing in the host check tests/host/lens_test.c.
 *
 * The places: the default lens is a 400 x 250 view with a 2 px outline,
 * so its frame is 404 x 254 centred on the pointer (lens.c). The default
 * accent of the default (dark) theme is #2D7DD2 (res/themes/dark.theme).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "proc/programs.h"
#include "security/agents.h"
#include "session/homes.h"
#include "session/session.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "test/ktest.h"

#define MAGNIFIER_CONF "/config/magnifier.conf"
#define ACCENT         0x2D7DD2u       /* 0x00RRGGBB, as the framebuffer */
#define FRAME_W        404
#define FRAME_H        254

static uint32_t pixel_at(int32_t x, int32_t y)
{
    uint32_t *row = screen_framebuffer_row((uint64_t)y);
    return row != NULL ? row[x] & 0xFFFFFFu : 0;
}

/* The lens's outline around pointer (px, py): its left and top edges, two
 * pixels each, in the accent - and the pixel just left of it not. */
static bool outline_at(int32_t px, int32_t py)
{
    int32_t x0 = px - FRAME_W / 2, y0 = py - FRAME_H / 2;
    return pixel_at(x0, py) == ACCENT && pixel_at(x0 + 1, py) == ACCENT &&
           pixel_at(px, y0) == ACCENT && pixel_at(px, y0 + 1) == ACCENT &&
           pixel_at(x0 + FRAME_W - 1, py) == ACCENT &&
           pixel_at(px, y0 + FRAME_H - 1) == ACCENT;
}

/* K792: the outline of a lens of frame fw x fh around (px, py). */
static bool outline_sized(int32_t px, int32_t py, int32_t fw, int32_t fh)
{
    int32_t x0 = px - fw / 2, y0 = py - fh / 2;
    return pixel_at(x0, py) == ACCENT && pixel_at(x0 + 1, py) == ACCENT &&
           pixel_at(x0 - 1, py) != ACCENT && pixel_at(px, y0) == ACCENT &&
           pixel_at(px, y0 - 1) != ACCENT && pixel_at(x0 + fw - 1, py) == ACCENT &&
           pixel_at(px, y0 + fh - 1) == ACCENT;
}

static bool wait_sized(int32_t px, int32_t py, int32_t fw, int32_t fh, uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms; waited += 50) {
        if (outline_sized(px, py, fw, fh))
            return true;
        thread_sleep_ms(50);
    }
    return false;
}

static bool any_outline_at(int32_t px, int32_t py)
{
    int32_t x0 = px - FRAME_W / 2, y0 = py - FRAME_H / 2;
    return pixel_at(x0, py) == ACCENT || pixel_at(px, y0) == ACCENT;
}

static bool wait_outline(int32_t px, int32_t py, bool shown, uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms; waited += 50) {
        if (shown ? outline_at(px, py) : !any_outline_at(px, py))
            return true;
        thread_sleep_ms(50);
    }
    return false;
}

static void pointer_at(int32_t x, int32_t y)
{
    uint64_t w = screen_width(), h = screen_height();
    uint32_t range = (uint32_t)((w - 1) * (h - 1));
    input_report_position((uint32_t)((uint64_t)x * (h - 1)), (uint32_t)((uint64_t)y * (w - 1)),
                          range, 0, 0);
    thread_sleep_ms(15);
}

static void tap(uint16_t code)
{
    input_report_key(code, true);
    thread_sleep_ms(20);
    input_report_key(code, false);
    thread_sleep_ms(40);
}

static void with_super(uint16_t code)
{
    input_report_key(KEY_LEFT_SUPER, true);
    thread_sleep_ms(20);
    tap(code);
    input_report_key(KEY_LEFT_SUPER, false);
    thread_sleep_ms(200);
}

/* Super and Alt held, `code` tapped (K792's lens size keys). */
static void with_super_alt(uint16_t code)
{
    input_report_key(KEY_LEFT_SUPER, true);
    input_report_key(KEY_LEFT_ALT, true);
    thread_sleep_ms(20);
    tap(code);
    input_report_key(KEY_LEFT_ALT, false);
    input_report_key(KEY_LEFT_SUPER, false);
    thread_sleep_ms(200);
}

/* `key = value` (spaces allowed) in a settings file's text. */
static bool conf_has(const char *text, const char *key, const char *value)
{
    size_t kn = strlen(key), vn = strlen(value);
    for (const char *at = text; (at = strstr(at, key)) != NULL; at += kn) {
        if (at != text && at[-1] != '\n')
            continue;
        const char *p = at + kn;
        while (*p == ' ')
            p++;
        if (*p++ != '=')
            continue;
        while (*p == ' ')
            p++;
        if (strncmp(p, value, vn) == 0 && (p[vn] == '\n' || p[vn] == '\0'))
            return true;
    }
    return false;
}

static void type(const char *text)
{
    for (; *text != '\0'; text++)
        if (*text >= 'a' && *text <= 'z')
            tap((uint16_t)(KEY_A + (*text - 'a')));
}

static int finish(struct process *p, uint64_t ms)
{
    if (p == NULL)
        return -1;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    return code;
}

static int wmtest_as(const char *mode, uint32_t agent)
{
    const char *argv[] = { "wmtest", mode };
    struct cred who = CRED_USER;
    struct process *p = NULL;
    int err = agent != 0
        ? process_spawn_agent("wmtest", argv, 2, NULL, "/", 0, &who, NULL, NULL, NULL, agent, &p)
        : process_spawn_as("wmtest", argv, 2, NULL, "/", 0, &who, &p);
    return err < 0 ? err : finish(p, 20000);
}

/* The pid of a running program called `name` (0: none). */
static int64_t running(const char *name)
{
    static struct process_info list[256];
    size_t n = process_snapshot(list, 256);
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].name, name) == 0 && list[i].state == PROCESS_ALIVE)
            return list[i].pid;
    return 0;
}

static bool wait_running(const char *name, bool alive, uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms; waited += 50) {
        if ((running(name) != 0) == alive)
            return true;
        thread_sleep_ms(50);
    }
    return false;
}

static void kill_named(const char *name)
{
    int64_t pid = running(name);
    struct process *p = pid != 0 ? process_find(pid) : NULL;
    if (p != NULL) {
        process_kill(p);
        process_put(p);
    }
    (void)wait_running(name, false, 5000);
}

/* The Magnifier as the person starts it: Super+R, its name, Enter. */
static bool start_magnifier(void)
{
    with_super(KEY_R);
    thread_sleep_ms(500);
    type("magnifier");
    tap(KEY_ENTER);
    if (!wait_running("magnifier", true, 10000))
        return false;
    thread_sleep_ms(1500);              /* its window, its ask, the lens */
    return true;
}

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p = NULL;
    input_reset_state();
    struct cred who = CRED_USER;
    if (process_spawn_as("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &who, &p) < 0)
        return NULL;
    for (int i = 0; i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    thread_sleep_ms(1000);
    return p;
}

static void stop_desktop(struct process *desktop)
{
    if (desktop == NULL)
        return;
    process_kill(desktop);
    int code = -1;
    process_wait(desktop, &code, false, timer_deadline_ms(5000));
    process_set_foreground(0);
    process_release(desktop);
    input_reset_state();
}

KTEST(desktop_shows_the_magnifiers_lens_and_refuses_everyone_else)
{
    if (screen_width() < 1024 || screen_height() < 700) {
        kprintf("    (skipped: the screen is %lux%lu)\n", (unsigned long)screen_width(),
                (unsigned long)screen_height());
        return;
    }
    char home[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("ktuser", UID_USER, home), 0);
    session_test_login("ktuser", CRED_USER);
    vfs_unlink(MAGNIFIER_CONF);         /* the Magnifier's defaults */
    uint32_t agent = 0;
    KCHECK_EQ(agent_create("ktmagnify", UID_USER, UID_ROOT, &agent), 0);
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    session_test_desktop_pid(desktop != NULL ? process_pid(desktop) : 0);

    /* Strangers: refused, nothing on the screen. */
    pointer_at(250, 400);
    KCHECK_EQ(wmtest_as("mag-stranger", 0), 0);
    int from_agent = wmtest_as("mag-stranger", agent);
    KCHECK(from_agent == 0 || from_agent == 3);
    thread_sleep_ms(300);
    KCHECK(!any_outline_at(250, 400));

    /* The real Magnifier: the lens around the pointer, in the accent. */
    KCHECK(start_magnifier());
    pointer_at(251, 400);               /* a move: the lens follows it */
    pointer_at(250, 400);
    KCHECK(wait_outline(250, 400, true, 3000));
    kprintf("    lens at (250, 400): left edge %06x, outside it %06x\n",
            (unsigned)pixel_at(250 - FRAME_W / 2, 400),
            (unsigned)pixel_at(250 - FRAME_W / 2 - 1, 400));
    KCHECK(pixel_at(250 - FRAME_W / 2 - 1, 400) != ACCENT);
    /* Moved with the pointer; the old place drawn again without it. */
    pointer_at(800, 300);
    KCHECK(wait_outline(800, 300, true, 3000));
    KCHECK(wait_outline(250, 400, false, 3000));

    /* Super+Esc: away at once; the Magnifier still runs. */
    with_super(KEY_ESCAPE);
    KCHECK(wait_outline(800, 300, false, 3000));
    KCHECK(running("magnifier") != 0);
    pointer_at(600, 350);               /* moving doesn't bring it back */
    thread_sleep_ms(300);
    KCHECK(!any_outline_at(600, 350));
    kill_named("magnifier");

    /* Its end: the lens goes with the program that showed it. */
    KCHECK(start_magnifier());
    pointer_at(601, 350);
    pointer_at(600, 350);
    KCHECK(wait_outline(600, 350, true, 3000));
    kill_named("magnifier");
    KCHECK(wait_outline(600, 350, false, 3000));

    /* K792: the person's keys from anywhere while the lens is on -
     * Super+Alt+Right wider, Super+Alt+Up shorter (50 px each), Super+Plus
     * a zoom step (4x -> 5x), Super+Minus and Super+Plus again - and the
     * Magnifier keeps what they made (its settings, written as it
     * closes with Alt+F4). */
    KCHECK(start_magnifier());
    pointer_at(601, 380);
    pointer_at(600, 380);
    KCHECK(wait_outline(600, 380, true, 3000));
    with_super_alt(KEY_RIGHT);
    KCHECK(wait_sized(600, 380, FRAME_W + 50, FRAME_H, 3000));
    with_super_alt(KEY_UP);
    KCHECK(wait_sized(600, 380, FRAME_W + 50, FRAME_H - 50, 3000));
    with_super(KEY_EQUAL);
    with_super(KEY_MINUS);
    with_super(KEY_KP_PLUS);
    thread_sleep_ms(500);               /* the Magnifier hears of each */
    input_report_key(KEY_LEFT_ALT, true);
    thread_sleep_ms(20);
    tap(KEY_F4);
    input_report_key(KEY_LEFT_ALT, false);
    KCHECK(wait_running("magnifier", false, 5000));
    KCHECK(wait_outline(600, 380, false, 3000));
    void *conf = NULL;
    size_t conf_size = 0;
    KCHECK_EQ(vfs_read_whole(MAGNIFIER_CONF, 4096, &conf, &conf_size), 0);
    if (conf != NULL) {
        char text[4097];
        size_t n = conf_size < 4096 ? conf_size : 4096;
        memcpy(text, conf, n);
        text[n] = '\0';
        kfree(conf);
        KCHECK(conf_has(text, "width", "450"));
        KCHECK(conf_has(text, "height", "200"));
        KCHECK(conf_has(text, "zoom", "500"));
        if (!conf_has(text, "zoom", "500"))
            kprintf("    magnifier.conf: %s\n", text);
    }
    kill_named("magnifier");

    stop_desktop(desktop);
    session_test_desktop_pid(0);
    agent_remove(agent, UID_ROOT);
    vfs_unlink(MAGNIFIER_CONF);
    session_test_forget();
    homes_session_begin("root", UID_ROOT, home);
}
