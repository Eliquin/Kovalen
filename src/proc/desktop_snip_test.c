/*
 * desktop_snip_test.c - Snip's capture on a real desktop (wm/protocol.h
 * "SNIP", desktop/snip.c, the Snip app in user/programs/snip).
 *
 * ktuser is logged in and the desktop runs as them. This test is the
 * person: it presses Super+Shift+S, drags with the real pointer and
 * presses Esc, and reads the real framebuffer and the clipboard.
 *
 *   strangers  `wmtest snip-stranger` - not /bin/snip - asks for a snip:
 *              refused "not Snip", and no capture screen comes; the same
 *              program as an agent: refused or not even connected;
 *   the key    Super+Shift+S starts Snip, which asks at once: the screen
 *              freezes and dims (a wallpaper pixel at half its
 *              brightness) and the bar shows the chosen way outlined in
 *              the person's accent;
 *   Esc        ends it with nothing taken: the screen as it was, the
 *              clipboard unchanged, Snip still running; the key again
 *              summons that Snip (no second one starts), and its own
 *              window is left out of the frozen picture;
 *   a drag     a rectangle dragged from (300, 300) to (500, 400) is
 *              taken: the screen comes back and Snip has put exactly
 *              that part (201 x 101 pixels) on the clipboard as a BMP;
 *   its end    a capture goes when the Snip that asked for it ends.
 * And on root's own desktop, where the person is root (owner, 25
 * December 2026), Snip takes snips as on any account.
 * The app's own rules (agents can't press New, Copy, the PNG, the
 * settings) are in `snip --selftest` (snip_test.c).
 *
 * The places (desktop/snip.c): the bar is 196 pixels wide, centred, 24
 * from the top; the Rectangle button its first, 40 x 36 at (bar.x + 8,
 * 30), outlined in the accent when chosen. The default accent of the
 * default (dark) theme is #2D7DD2.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "proc/programs.h"
#include "proc/clipboard.h"
#include "proc/accounts.h"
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

#define SNIP_CONF   "/config/snip.conf"
#define ACCENT      0x2D7DD2u       /* 0x00RRGGBB, as the framebuffer */
#define PROBE_X     1220            /* a wallpaper pixel right of Snip's */
#define PROBE_Y     450             /* window and its shadow           */
#define CENTRE_X    ((int32_t)screen_width() / 2)   /* the middle of the screen: */
#define CENTRE_Y    ((int32_t)screen_height() / 2)  /* inside Snip's window      */

static uint32_t pixel_at(int32_t x, int32_t y)
{
    uint32_t *row = screen_framebuffer_row((uint64_t)y);
    return row != NULL ? row[x] & 0xFFFFFFu : 0;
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

static int count_named(const char *name)
{
    static struct process_info list[256];
    size_t n = process_snapshot(list, 256);
    int count = 0;
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].name, name) == 0 && list[i].state == PROCESS_ALIVE)
            count++;
    return count;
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

static struct process *start_desktop_as(struct cred who)
{
    static const char *const argv[] = { "desktop" };
    struct process *p = NULL;
    input_reset_state();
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

/* The Rectangle button's top edge, in the accent, while capturing. */
static bool bar_shown(void)
{
    int32_t bar_x = (int32_t)(screen_width() - 196) / 2;
    return pixel_at(bar_x + 8 + 20, 30) == ACCENT;
}

static bool wait_bar(bool shown, uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms; waited += 50) {
        if (bar_shown() == shown)
            return true;
        thread_sleep_ms(50);
    }
    return false;
}

static void press_snip_keys(void)
{
    input_report_key(KEY_LEFT_SUPER, true);
    input_report_key(KEY_LEFT_SHIFT, true);
    thread_sleep_ms(20);
    tap(KEY_S);
    input_report_key(KEY_LEFT_SHIFT, false);
    input_report_key(KEY_LEFT_SUPER, false);
    thread_sleep_ms(200);
}

static void drag(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    uint64_t w = screen_width(), h = screen_height();
    uint32_t range = (uint32_t)((w - 1) * (h - 1));
#define AT(x, y, b) input_report_position((uint32_t)((uint64_t)(x) * (h - 1)), \
                                          (uint32_t)((uint64_t)(y) * (w - 1)), range, 0, (b))
    AT(x0, y0, 0);
    thread_sleep_ms(30);
    AT(x0, y0, BUTTON_LEFT);
    thread_sleep_ms(30);
    for (int i = 1; i <= 4; i++) {
        AT(x0 + (x1 - x0) * i / 4, y0 + (y1 - y0) * i / 4, BUTTON_LEFT);
        thread_sleep_ms(30);
    }
    AT(x1, y1, 0);
#undef AT
    thread_sleep_ms(100);
}

KTEST(desktop_lets_the_person_snip_and_refuses_everyone_else)
{
    if (screen_width() < 1024 || screen_height() < 700) {
        kprintf("    (skipped: the screen is %lux%lu)\n", (unsigned long)screen_width(),
                (unsigned long)screen_height());
        return;
    }
    char home[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("ktuser", UID_USER, home), 0);
    session_test_login("ktuser", CRED_USER);
    account_session_set(UID_USER);      /* the clipboard is the session's (clipboard.c) */
    vfs_unlink(SNIP_CONF);              /* Snip's defaults: a rectangle, no delay */
    uint32_t agent = 0;
    KCHECK_EQ(agent_create("ktsnip", UID_USER, UID_ROOT, &agent), 0);
    struct process *desktop = start_desktop_as(CRED_USER);
    KCHECK(desktop != NULL);
    session_test_desktop_pid(desktop != NULL ? process_pid(desktop) : 0);
    pointer_at(900, 650);
    thread_sleep_ms(300);
    uint32_t before = pixel_at(PROBE_X, PROBE_Y);
    uint32_t centre = pixel_at(CENTRE_X, CENTRE_Y);    /* where Snip's window will be */

    /* Strangers: refused, no capture screen. */
    KCHECK_EQ(wmtest_as("snip-stranger", 0), 0);
    int from_agent = wmtest_as("snip-stranger", agent);
    KCHECK(from_agent == 0 || from_agent == 3);
    thread_sleep_ms(300);
    KCHECK(!bar_shown());

    /* Super+Shift+S: Snip starts and the screen freezes, dimmed. */
    struct clipboard_info clip;
    clipboard_info(&clip);
    uint64_t sequence = clip.sequence;
    press_snip_keys();
    KCHECK(wait_running("snip", true, 10000));
    KCHECK(wait_bar(true, 5000));
    uint32_t dimmed = pixel_at(PROBE_X, PROBE_Y);
    kprintf("    capturing: wallpaper %06x -> %06x\n", (unsigned)before, (unsigned)dimmed);
    KCHECK_EQ(dimmed, (before >> 1) & 0x7F7F7Fu);

    /* Esc: nothing taken, the screen back, Snip still there. */
    tap(KEY_ESCAPE);
    KCHECK(wait_bar(false, 3000));
    thread_sleep_ms(200);
    KCHECK_EQ(pixel_at(PROBE_X, PROBE_Y), before);
    clipboard_info(&clip);
    KCHECK_EQ(clip.sequence, sequence);
    KCHECK(running("snip") != 0);

    /* The key again, Snip running: the same Snip asks (no second one). */
    press_snip_keys();
    KCHECK(wait_bar(true, 5000));
    KCHECK_EQ(count_named("snip"), 1);
    /* Its window is on the screen now, but not in the frozen picture:
     * the wallpaper under it, dimmed. */
    KCHECK_EQ(pixel_at(CENTRE_X, CENTRE_Y), (centre >> 1) & 0x7F7F7Fu);

    /* A drag: exactly that part, on the clipboard. */
    drag(300, 300, 500, 400);
    KCHECK(wait_bar(false, 3000));
    bool copied = false;
    for (int i = 0; i < 60 && !copied; i++) {
        clipboard_info(&clip);
        copied = clip.sequence != sequence && (clip.formats & (1u << CLIPBOARD_IMAGE));
        if (!copied)
            thread_sleep_ms(50);
    }
    KCHECK(copied);
    /* A 24-bit BMP of 201 x 101: 54 header bytes, rows of 603 + 1 padding. */
    kprintf("    the snip on the clipboard: %lu bytes\n",
            (unsigned long)clip.size[CLIPBOARD_IMAGE]);
    KCHECK_EQ(clip.size[CLIPBOARD_IMAGE], 54u + 604u * 101u);
    thread_sleep_ms(200);
    KCHECK_EQ(pixel_at(PROBE_X, PROBE_Y), before);

    /* Its end: the capture goes with the Snip that asked. */
    KCHECK(running("snip") != 0);
    kill_named("snip");
    press_snip_keys();
    KCHECK(wait_running("snip", true, 10000));
    KCHECK(wait_bar(true, 5000));
    kill_named("snip");
    KCHECK(wait_bar(false, 3000));
    thread_sleep_ms(200);
    KCHECK_EQ(pixel_at(PROBE_X, PROBE_Y), before);

    stop_desktop(desktop);
    session_test_desktop_pid(0);
    agent_remove(agent, UID_ROOT);
    vfs_unlink(SNIP_CONF);
    account_session_set(UID_ROOT);
    session_test_forget();
    homes_session_begin("root", UID_ROOT, home);
}

/* Root's own desktop: the person logged in is root, so root's Snip is
 * theirs (the owner found it refused there on the Legion). */
KTEST(desktop_lets_root_snip_on_roots_own_desktop)
{
    if (screen_width() < 1024 || screen_height() < 700) {
        kprintf("    (skipped: the screen is %lux%lu)\n", (unsigned long)screen_width(),
                (unsigned long)screen_height());
        return;
    }
    char home[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("root", UID_ROOT, home), 0);
    session_test_login("root", CRED_ROOT);
    account_session_set(UID_ROOT);
    vfs_unlink(SNIP_CONF);
    struct process *desktop = start_desktop_as(CRED_ROOT);
    KCHECK(desktop != NULL);
    session_test_desktop_pid(desktop != NULL ? process_pid(desktop) : 0);
    pointer_at(900, 650);
    thread_sleep_ms(300);
    uint32_t before = pixel_at(PROBE_X, PROBE_Y);

    press_snip_keys();
    KCHECK(wait_running("snip", true, 10000));
    KCHECK(wait_bar(true, 5000));
    KCHECK_EQ(pixel_at(PROBE_X, PROBE_Y), (before >> 1) & 0x7F7F7Fu);
    tap(KEY_ESCAPE);
    KCHECK(wait_bar(false, 3000));
    kill_named("snip");

    stop_desktop(desktop);
    session_test_desktop_pid(0);
    vfs_unlink(SNIP_CONF);
    session_test_forget();
}
