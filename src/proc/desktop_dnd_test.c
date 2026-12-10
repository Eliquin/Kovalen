/*
 * desktop_dnd_test.c - files on the desktop, and drag and drop between
 * windows (user/programs/desktop: icons.c, dnd.c; wm/protocol.h, "DRAG
 * AND DROP").
 *
 *   `desktop --selftest`   the desktop icons' rules without a screen, in
 *                          /tmp: "New folder", "New folder (2)"... and
 *                          "New text file (2).txt" with collisions and
 *                          gaps, the grid's order, and what a drop does
 *                          (same volume moves, Ctrl copies, Shift moves,
 *                          a folder never into itself or where it is),
 *                          a drop on the Trash and the rename box (also
 *                          alone: `desktop --selftest trash-rename`);
 *   a real desktop, with this test's pointer and keyboard -
 *     wmtest dnd-target    a window filling the screen that takes drops;
 *     wmtest dnd-source    a small window on it that drags two paths four
 *                          times: dropped (a move), dropped with Ctrl held
 *                          (a copy), cancelled with Esc over the target,
 *                          and let go over the panel (nothing takes it);
 *     wmtest dnd-raw       the protocol broken by hand: no press, another
 *                          program's window, payloads too big or badly
 *                          formed, pieces out of order, a second drag, the
 *                          paths' copy written to, someone else's cancel,
 *                          the button let go before the list was complete.
 * Files' own rules for drops (drop_choose, drop_problem) are in `files
 * --selftest` (files_test.c).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/programs.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "lib/format.h"
#include "lib/string.h"
#include "test/ktest.h"

#define DND_TARGET_FILE "/tmp/dnd.target"
#define DND_SOURCE_FILE "/tmp/dnd.source"
#define DND_ROUND_FILE  "/tmp/dnd.round"
#define DND_RAW_READY   "/tmp/dnd.raw-ready"
#define DND_RAW_REPRESS "/tmp/dnd.raw-repress"
#define DND_RAW_RELEASE "/tmp/dnd.raw-release"
#define DND_DONE_FILE   "/tmp/dnd.done"

static const char *const dnd_files[] = {
    DND_TARGET_FILE, DND_SOURCE_FILE, DND_ROUND_FILE "1", DND_ROUND_FILE "2",
    DND_ROUND_FILE "3", DND_ROUND_FILE "4", DND_RAW_READY, DND_RAW_REPRESS,
    DND_RAW_RELEASE, DND_DONE_FILE,
};

static void forget_files(void)
{
    for (size_t i = 0; i < sizeof dnd_files / sizeof dnd_files[0]; i++)
        vfs_unlink(dnd_files[i]);
}

static bool file_exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

static bool wait_file(const char *path, uint64_t ms)
{
    for (uint64_t waited = 0; waited < ms && !file_exists(path); waited += 50)
        thread_sleep_ms(50);
    return file_exists(path);
}

/* Does folder `path` hold an entry whose name starts with `prefix`? */
static bool folder_has_prefix(const char *path, const char *prefix)
{
    struct vfs_file *dir;
    if (vfs_open(path, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return false;
    struct file_entry entry;
    bool found = false;
    while (!found && vfs_readdir(dir, &entry) == 1)
        found = strncmp(entry.name, prefix, strlen(prefix)) == 0;
    vfs_close(dir);
    return found;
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

static struct process *start(const char *program, const char *mode)
{
    const char *argv[] = { program, mode };
    struct process *p;
    if (process_spawn(program, argv, mode != NULL ? 2 : 1, NULL, &p) < 0)
        return NULL;
    return p;
}

KTEST(desktop_icons_selftest_passes)
{
    struct process *p = start("desktop", "--selftest");
    KCHECK(p != NULL);
    KCHECK_EQ(finish(p, 60000), 0);
    KCHECK(!folder_has_prefix("/tmp", "desktop-selftest-"));
}

/*
 * A drop on the Trash, and the rename box (K262, K264). The only Trash a
 * drag can reach is Files' sidebar place, whose place on the screen this
 * test can't know (Files lays its window out itself), so the decisions
 * are checked without a pointer: `desktop --selftest trash-rename` -
 * always a move to the Trash, Ctrl or not; refused for the Trash itself,
 * what is in it, volumes and read-only volumes, in Delete's words; then
 * the in-place rename's field with 200- and 255-byte names, the stem
 * selected, Shift and mouse selection, and renames on disk.
 */
KTEST(desktop_trash_drop_and_rename_box_rules_hold)
{
    const char *argv[] = { "desktop", "--selftest", "trash-rename" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn("desktop", argv, 3, NULL, &p), 0);
    KCHECK_EQ(finish(p, 60000), 0);
    KCHECK(!folder_has_prefix("/tmp", "desktop-selftest-"));
}

/* ------------------------------------------------- the pointer and keys -- */

static uint32_t held;                   /* the buttons held now */

/* The pointer to (x, y) in screen pixels, exactly (input_report_position
 * scales 0..range to 0..size-1). */
static void pointer_at(int32_t x, int32_t y)
{
    uint64_t w = screen_width(), h = screen_height();
    uint32_t range = (uint32_t)((w - 1) * (h - 1));
    input_report_position((uint32_t)((uint64_t)x * (h - 1)), (uint32_t)((uint64_t)y * (w - 1)),
                          range, 0, held);
    thread_sleep_ms(15);
}

static void buttons(int32_t x, int32_t y, uint32_t now)
{
    held = now;
    pointer_at(x, y);
}

/* From (x0, y0) to (x1, y1) in small steps, slowly enough for programs
 * to see every one. */
static void glide(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    const int steps = 24;
    for (int i = 1; i <= steps; i++)
        pointer_at(x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps);
}

static void key(uint16_t code)
{
    input_report_key(code, true);
    thread_sleep_ms(20);
    input_report_key(code, false);
    thread_sleep_ms(20);
}

/* ------------------------------------------------------- the desktop -- */

static struct process *start_desktop(void)
{
    static const char *const argv[] = { "desktop" };
    struct process *p;
    input_reset_state();
    held = 0;
    if (process_spawn_flags("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &p) < 0)
        return NULL;
    for (int i = 0; i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    thread_sleep_ms(300);               /* its first frame */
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

/*
 * The four drags of dnd-source. The target fills the screen (its frame
 * the whole work area); the source, opened after it, stands at the first
 * cascade place: its frame at (60, work top + 30), 200 x 150 of contents
 * under its title bar. (161, 130) is inside those contents whether the
 * panel is at the top (work top 28) or the taskbar at the bottom (0).
 * 0, or the round that went wrong.
 */
static int drag_rounds(void)
{
    int32_t w = (int32_t)screen_width(), h = (int32_t)screen_height();
    const int32_t sx = 161, sy = 130;
    int32_t tx = w * 3 / 4, ty = h * 3 / 4;
    for (int round = 1; round <= 4; round++) {
        pointer_at(sx, sy);
        thread_sleep_ms(100);
        buttons(sx, sy, BUTTON_LEFT);
        thread_sleep_ms(100);
        glide(sx, sy, sx + 20, sy + 10);        /* the source starts its drag */
        thread_sleep_ms(300);
        glide(sx + 20, sy + 10, tx, ty);        /* ... over the target */
        thread_sleep_ms(300);
        if (round == 2) {
            input_report_key(KEY_LEFT_CTRL, true);   /* a copy */
            thread_sleep_ms(300);
            pointer_at(tx + 3, ty + 3);
            thread_sleep_ms(300);
        } else if (round == 3) {
            key(KEY_ESCAPE);                    /* never mind */
            thread_sleep_ms(200);
        } else if (round == 4) {
            glide(tx, ty, w / 2, 2);            /* the panel, or a title bar */
            thread_sleep_ms(300);
        }
        buttons(round == 4 ? w / 2 : tx, round == 4 ? 2 : ty, 0);
        if (round == 2)
            input_report_key(KEY_LEFT_CTRL, false);
        char name[32];
        ksnprintf(name, sizeof name, "%s%d", DND_ROUND_FILE, round);
        if (!wait_file(name, 10000))
            return round;
        thread_sleep_ms(200);
    }
    return 0;
}

/* dnd-raw's window is on top in the middle: press there, and follow its
 * requests. 0, or the step that went wrong. */
static int raw_round(struct process *raw)
{
    int32_t cx = (int32_t)screen_width() / 2, cy = (int32_t)screen_height() / 2;
    if (!wait_file(DND_RAW_READY, 20000))
        return 1;
    pointer_at(cx, cy);
    thread_sleep_ms(100);
    buttons(cx, cy, BUTTON_LEFT);
    if (!wait_file(DND_RAW_REPRESS, 30000)) {
        buttons(cx, cy, 0);
        return 2;
    }
    buttons(cx, cy, 0);
    thread_sleep_ms(200);
    buttons(cx, cy, BUTTON_LEFT);
    bool asked = wait_file(DND_RAW_RELEASE, 20000);
    thread_sleep_ms(100);
    buttons(cx, cy, 0);
    if (!asked)
        return 3;
    return finish(raw, 30000) == 0 ? 0 : 4;
}

KTEST(desktop_drags_files_between_windows)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    forget_files();
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    struct process *target = start("wmtest", "dnd-target");
    bool target_ready = wait_file(DND_TARGET_FILE, 20000);
    thread_sleep_ms(300);
    struct process *source = target_ready ? start("wmtest", "dnd-source") : NULL;
    bool source_ready = source != NULL && wait_file(DND_SOURCE_FILE, 20000);
    thread_sleep_ms(300);
    int rounds = source_ready ? drag_rounds() : -1;
    int source_code = finish(source, 20000);
    struct process *raw = target_ready ? start("wmtest", "dnd-raw") : NULL;
    int raw_result = raw != NULL ? raw_round(raw) : -1;
    if (raw_result != 0 && raw_result != 4)
        finish(raw, 1000);
    /* The target checks what it saw, and leaves. */
    struct vfs_file *f;
    if (vfs_open(DND_DONE_FILE, FILE_WRITE | FILE_CREATE, &f) == 0)
        vfs_close(f);
    int target_code = finish(target, 20000);
    stop_desktop(desktop);
    forget_files();
    KCHECK(target_ready);
    KCHECK(source_ready);
    KCHECK_EQ(rounds, 0);
    KCHECK_EQ(source_code, 0);
    KCHECK_EQ(raw_result, 0);
    KCHECK_EQ(target_code, 0);
    KCHECK(!screen_console_detached());
}
