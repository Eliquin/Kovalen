/*
 * frames_test.c - tests for frame pacing and the window list (debt K9).
 *
 * The kernel's part is small and tested directly:
 *   - display_edid_refresh_mhz: the refresh rate read from a monitor's
 *     EDID, with made-up EDIDs (good, damaged, interlaced, other sizes);
 *   - display_sweep: the order in which SYS_DISPLAY_PRESENT copies a
 *     frame - one pass from the top row to the bottom one, so a frame can
 *     tear at most once.
 * The rest lives in user space (the desktop's compositor and the wm
 * library) and is tested the way programs use it: a real desktop is
 * started and `wmtest` runs against it -
 *   wmtest frames   callbacks once per frame at the period, none while
 *                   minimized, a fast program paced, a stalled program
 *                   holding nobody up, a one-window change repainting
 *                   only its rectangle, no memory growth over 300 frames;
 *   wmtest list     the window list, its change events, and activate /
 *                   minimize / restore / polite close, also of another
 *                   program's window;
 *   wmtest perm-*   the permission rule: a program of another user sees
 *                   none of root's windows and may not act on them;
 *   wmtest list-flood(-raw)   a watcher that reads nothing loses change
 *                   events, gets one "list again" marker, and lists right.
 * Finally the whole round - desktop, programs, windows, frames - must give
 * back every page of kernel memory (mm/leakcheck.h).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/cred.h"
#include "proc/port.h"
#include "proc/syscall_display.h"
#include "abi/display.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "mm/leakcheck.h"
#include "net/inet.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "test/ktest.h"

/* ------------------------------------------------------------ the EDID -- */

/* An EDID with a valid header and one detailed timing per entry of
 * `timings` (in the order given), checksum fixed up. */
struct timing {
    uint32_t clock_10khz;
    uint32_t h_active, h_blank, v_active, v_blank;
    bool     interlaced;
};

static void make_edid(uint8_t edid[128], const struct timing *timings, int count)
{
    static const uint8_t header[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    memset(edid, 0, 128);
    memcpy(edid, header, sizeof header);
    edid[18] = 1;                       /* EDID 1.4 */
    edid[19] = 4;
    for (int d = 0; d < count && d < 4; d++) {
        uint8_t *t = edid + 54 + d * 18;
        const struct timing *m = &timings[d];
        t[0] = (uint8_t)(m->clock_10khz & 0xFF);
        t[1] = (uint8_t)(m->clock_10khz >> 8);
        t[2] = (uint8_t)(m->h_active & 0xFF);
        t[3] = (uint8_t)(m->h_blank & 0xFF);
        t[4] = (uint8_t)(((m->h_active >> 8) << 4) | (m->h_blank >> 8));
        t[5] = (uint8_t)(m->v_active & 0xFF);
        t[6] = (uint8_t)(m->v_blank & 0xFF);
        t[7] = (uint8_t)(((m->v_active >> 8) << 4) | (m->v_blank >> 8));
        t[17] = m->interlaced ? 0x80 : 0x18;
    }
    /* A text descriptor in a free slot: pixel clock 0, must be skipped. */
    if (count < 4) {
        uint8_t *t = edid + 54 + count * 18;
        t[3] = 0xFC;                    /* "monitor name" */
        memcpy(t + 5, "TEST\n", 5);
    }
    uint8_t sum = 0;
    for (int i = 0; i < 127; i++)
        sum = (uint8_t)(sum + edid[i]);
    edid[127] = (uint8_t)(0x100 - sum);
}

KTEST(display_reads_the_refresh_rate_from_the_edid)
{
    /* 1920x1080 at 60 Hz (CEA-861: 148.5 MHz, 2200 x 1125 in all). */
    static const struct timing hd60 = { 14850, 1920, 280, 1080, 45, false };
    /* 1920x1080 at 144 Hz: 2080 x 1157 at 346.55 MHz. */
    static const struct timing hd144 = { 34655, 1920, 160, 1080, 77, false };
    /* 1280x800 at 75 Hz (what QEMU's display reports): 1680 x 831, 104.7 MHz. */
    static const struct timing wx75 = { 10470, 1280, 400, 800, 31, false };
    uint8_t edid[128];

    make_edid(edid, &hd60, 1);
    KCHECK_EQ(display_edid_refresh_mhz(edid, 1920, 1080), 60000);
    /* Another size: nothing to say about it. */
    KCHECK_EQ(display_edid_refresh_mhz(edid, 1280, 800), 0);

    /* The first timing of the right size wins (the preferred one). */
    struct timing two[3] = { wx75, hd144, hd60 };
    make_edid(edid, two, 3);
    uint32_t mhz = display_edid_refresh_mhz(edid, 1920, 1080);
    KCHECK(mhz >= 143950 && mhz <= 144050);
    mhz = display_edid_refresh_mhz(edid, 1280, 800);
    KCHECK(mhz >= 74950 && mhz <= 75050);

    /* A damaged EDID is not believed at all. */
    make_edid(edid, &hd60, 1);
    edid[60] ^= 0x01;
    KCHECK_EQ(display_edid_refresh_mhz(edid, 1920, 1080), 0);
    make_edid(edid, &hd60, 1);
    edid[0] = 0x01;
    KCHECK_EQ(display_edid_refresh_mhz(edid, 1920, 1080), 0);
    KCHECK_EQ(display_edid_refresh_mhz(NULL, 1920, 1080), 0);

    /* Interlaced timings and impossible rates don't count. */
    struct timing laced = hd60;
    laced.interlaced = true;
    make_edid(edid, &laced, 1);
    KCHECK_EQ(display_edid_refresh_mhz(edid, 1920, 1080), 0);
    struct timing slow = hd60;
    slow.clock_10khz = 100;             /* 1 MHz: well under 20 Hz */
    make_edid(edid, &slow, 1);
    KCHECK_EQ(display_edid_refresh_mhz(edid, 1920, 1080), 0);

    /* No descriptors at all (every pixel clock 0). */
    make_edid(edid, NULL, 0);
    KCHECK_EQ(display_edid_refresh_mhz(edid, 1920, 1080), 0);
}

/* ------------------------------------------------- the copy's order -- */

#define SWEEP_ROWS 64
static struct {
    int32_t last_y, last_x;
    bool    in_order;
    uint64_t pixels;
    uint8_t covered[SWEEP_ROWS][SWEEP_ROWS];  /* times each pixel was copied */
    int     stop_after;                       /* rows; 0 = never stop */
    int     checks;
} sweep;

static int record_row(void *context, int32_t y, int32_t x, int32_t w)
{
    (void)context;
    if (y < sweep.last_y || (y == sweep.last_y && x <= sweep.last_x))
        sweep.in_order = false;
    sweep.last_y = y;
    sweep.last_x = x;
    sweep.pixels += (uint64_t)w;
    for (int32_t i = x; i < x + w; i++)
        if (y >= 0 && y < SWEEP_ROWS && i >= 0 && i < SWEEP_ROWS)
            sweep.covered[y][i]++;
    return 0;
}

static int record_check(void *context)
{
    (void)context;
    sweep.checks++;
    return sweep.stop_after != 0 && sweep.last_y >= sweep.stop_after ? -EINTR : 0;
}

KTEST(display_present_copies_a_frame_in_one_downward_sweep)
{
    /* Three rectangles given bottom first and out of left-right order;
     * two share rows. */
    static const struct display_rect rects[3] = {
        { 30, 40, 10, 20 },             /* rows 40..59 */
        { 20, 5, 8, 30 },               /* rows 5..34, right of the next */
        { 2, 10, 6, 6 },                /* rows 10..15 */
    };
    memset(&sweep, 0, sizeof sweep);
    sweep.last_y = -1;
    sweep.last_x = -1;
    sweep.in_order = true;
    KCHECK_EQ(display_sweep(rects, 3, record_row, record_check, NULL), 0);
    KCHECK(sweep.in_order);                     /* top to bottom, left to right */
    KCHECK_EQ(sweep.pixels, 10 * 20 + 8 * 30 + 6 * 6);
    bool exact = true;
    for (int y = 0; y < SWEEP_ROWS; y++)
        for (int x = 0; x < SWEEP_ROWS; x++) {
            int want = 0;
            for (int r = 0; r < 3; r++)
                if (x >= rects[r].x && x < rects[r].x + rects[r].w && y >= rects[r].y &&
                    y < rects[r].y + rects[r].h)
                    want = 1;
            if (sweep.covered[y][x] != want)
                exact = false;
        }
    KCHECK(exact);                              /* every pixel exactly once */
    KCHECK(sweep.checks >= 1);

    /* A stop request (revoked screen, killed caller) ends it early with
     * that error. */
    memset(&sweep, 0, sizeof sweep);
    sweep.last_y = -1;
    sweep.last_x = -1;
    sweep.in_order = true;
    sweep.stop_after = 6;
    static const struct display_rect tall = { 0, 0, 4, 200 };
    KCHECK_EQ(display_sweep(&tall, 1, record_row, record_check, NULL), -EINTR);
    KCHECK(sweep.pixels < 4 * 200);
    KCHECK_EQ(display_sweep(&tall, 0, record_row, record_check, NULL), 0);
}

/* ------------------------------------------- with a real desktop -- */

#define TARGET_FILE "/tmp/wmtest.target"
#define DONE_FILE   "/tmp/wmtest.done"

static bool file_exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

/* Wait for p to finish, at most ms milliseconds; its exit code, or -1. */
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

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p;
    input_reset_state();
    if (process_spawn_flags("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &p) < 0)
        return NULL;
    /* Wait until it publishes its port: a program started before that
     * finds no desktop and tries the screen itself (which is busy). */
    for (int i = 0; i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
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

/* `wmtest <mode>` as root; its exit code (-1: it hung). */
static int run_wmtest(const char *mode, uint64_t ms)
{
    const char *argv[] = { "wmtest", mode };
    struct process *p;
    if (process_spawn("wmtest", argv, 2, NULL, &p) < 0)
        return -1;
    return finish(p, ms);
}

/* The permission rule: root's window (perm-target) against a program of
 * another user (perm-other). Both must pass: 0, or what went wrong (the
 * failing step's number) - never a return half-way, so the caller can
 * always stop the desktop before it checks (a desktop left running
 * would fail every later test that wants the screen or the input). */
static int permission_round(void)
{
    vfs_unlink(TARGET_FILE);
    vfs_unlink(DONE_FILE);
    const char *target_argv[] = { "wmtest", "perm-target" };
    struct process *target = NULL;
    int result = 0;
    if (process_spawn("wmtest", target_argv, 2, NULL, &target) < 0)
        return 1;
    for (int i = 0; i < 200 && !file_exists(TARGET_FILE); i++)
        thread_sleep_ms(50);
    if (!file_exists(TARGET_FILE))
        result = 2;
    const char *other_argv[] = { "wmtest", "perm-other" };
    struct cred user = CRED_USER;
    struct process *other = NULL;
    if (result == 0 && process_spawn_as("wmtest", other_argv, 2, NULL, "/", 0, &user, &other) < 0)
        result = 3;
    if (result == 0 && finish(other, 30000) != 0)
        result = 4;
    /* Without a DONE_FILE the target gives up by itself; wait for it. */
    if (finish(target, 30000) != 0 && result == 0)
        result = 5;
    vfs_unlink(TARGET_FILE);
    vfs_unlink(DONE_FILE);
    return result;
}

KTEST(desktop_paces_frames_and_keeps_a_window_list)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    int frames = run_wmtest("frames", 90000);
    int list = run_wmtest("list", 60000);
    int permission = permission_round();
    stop_desktop(desktop);
    KCHECK_EQ(frames, 0);
    KCHECK_EQ(list, 0);
    KCHECK_EQ(permission, 0);
    KCHECK(!screen_console_detached());
}

/* K123: a watcher too busy to read its window-list changes loses some;
 * it is told so once ("list again"), and a list made then is right -
 * through the wm library and by hand. */
KTEST(desktop_tells_a_busy_watcher_to_list_again)
{
    if (screen_width() == 0)
        return;
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    int library = run_wmtest("list-flood", 60000);
    int raw = run_wmtest("list-flood-raw", 60000);
    stop_desktop(desktop);
    KCHECK_EQ(library, 0);
    KCHECK_EQ(raw, 0);
    KCHECK(!screen_console_detached());
}

/* A title the desktop's full queue refused is sent again by the wm
 * library, not lost (the Video Player's title, its hidden pointer). */
KTEST(a_title_the_busy_desktop_refused_still_arrives)
{
    if (screen_width() == 0)
        return;
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    int r = run_wmtest("title-kept", 60000);
    stop_desktop(desktop);
    KCHECK_EQ(r, 0);
    KCHECK(!screen_console_detached());
}

/* The same programs, twice more: the second round must leave the kernel
 * exactly as the first did (the first warms the caches). 0, or which
 * part failed; the desktop is always stopped. */
static int leak_round(void)
{
    struct process *desktop = start_desktop();
    if (desktop == NULL)
        return 1;
    int list = run_wmtest("list", 60000);
    int permission = permission_round();
    stop_desktop(desktop);
    return list != 0 ? 2 : permission != 0 ? 10 + permission : 0;
}

KTEST(desktop_windows_and_frames_give_back_all_kernel_memory)
{
    if (screen_width() == 0)
        return;
    struct mem_snapshot idle, before, after;
    tcp_end_time_wait_for_tests();
    mem_snapshot_now(&idle);
    KCHECK_EQ(leak_round(), 0);                  /* warm-up */
    KCHECK(mem_settle(idle.threads, 10000, &before));
    KCHECK_EQ(leak_round(), 0);
    tcp_end_time_wait_for_tests();
    /* The block cache is left out (leakcheck.h, 9.; K741): the desktop
     * reads its settings and icons, and the log keeper writes, through
     * the system disk's block cache - 3 blocks more than before were
     * seen with 4 CPUs. Each block is a clean copy, given back on
     * demand; no leak of the desktop's. */
    KCHECK(mem_settle_like_apart_from_disk_cache(&before, 10000, &after));
    KCHECK(after.threads <= before.threads); /* fewer: an earlier test's thread ended; no leak */
    KCHECK_EQ(mem_heap_apart_from_disk_cache(&after), mem_heap_apart_from_disk_cache(&before));
    KCHECK_EQ(mem_pages_apart_from_disk_cache(&after), mem_pages_apart_from_disk_cache(&before));
    KCHECK_EQ(after.empty_kernel_tables, 0);
}
