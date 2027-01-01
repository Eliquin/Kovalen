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
 *                          then 1000 paths, too many for pieces: sent in
 *                          shared memory (K263) and dropped, the target
 *                          checking every one;
 *     wmtest dnd-raw       the protocol broken by hand: no press, another
 *                          program's window, payloads too big or badly
 *                          formed, pieces out of order, a second drag, the
 *                          paths' copy written to, someone else's cancel,
 *                          the button let go before the list was complete;
 *                          and big drags in shared memory gone wrong (none
 *                          attached, a port, too short for what is
 *                          announced, over the limits, a bad list in it):
 *                          refused, and the desktop carries on.
 *     wmtest islands       a program's live islands (K1310 step 2): set,
 *                          changed in place, its button pressed and sent
 *                          back, gone with the program.
 * The kernel's half of a big drag, MEMORY_SHM_SIZE, is in syscalltest.
 * Files' own rules for drops (drop_choose, drop_problem) are in `files
 * --selftest` (files_test.c).
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/programs.h"
#include "proc/cred.h"
#include "session/homes.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "lib/format.h"
#include "lib/kprintf.h"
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
    DND_ROUND_FILE "3", DND_ROUND_FILE "4", DND_ROUND_FILE "5", DND_RAW_READY, DND_RAW_REPRESS,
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

/*
 * The desktop's own dialogs (dialogs.c; TK7): `desktop --selftest
 * dialogs` checks them without a screen and draws each one's reference
 * picture (saved to the host disk when it is there, golden.h).
 */
KTEST(desktop_dialogs_pass_their_selftest)
{
    const char *with_disk[] = { "desktop", "--selftest", "dialogs", "--golden-out",
                                "/disk/Kovalen Golden" };
    const char *plain[] = { "desktop", "--selftest", "dialogs" };
    bool disk = vfs_mounted_at("/disk") != NULL;
    struct process *p = NULL;
    KCHECK_EQ(process_spawn("desktop", disk ? with_disk : plain, disk ? 5 : 3, NULL, &p), 0);
    KCHECK_EQ(finish(p, 60000), 0);
}

/*
 * The Pantheon screen (shellscene.c): the panel and each of its
 * drop-downs drawn without a screen, as reference pictures.
 */
KTEST(desktop_shell_scene_draws_as_before)
{
    const char *with_disk[] = { "desktop", "--selftest", "shell", "--golden-out",
                                "/disk/Kovalen Golden" };
    const char *plain[] = { "desktop", "--selftest", "shell" };
    bool disk = vfs_mounted_at("/disk") != NULL;
    struct process *p = NULL;
    KCHECK_EQ(process_spawn("desktop", disk ? with_disk : plain, disk ? 5 : 3, NULL, &p), 0);
    KCHECK_EQ(finish(p, 60000), 0);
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

/*
 * The icons' places (K260), without a screen: `desktop --selftest
 * places` - the grid sorted with nothing saved, saved places first and
 * the rest around them, two names on one cell, cells off a smaller grid
 * (placed elsewhere, still saved), "N more" when they don't all fit,
 * moving one and several icons, Align, and desktop.conf's [icons]
 * written and read back (odd names, pruning, rename, forget, the limit).
 */
KTEST(desktop_icon_places_are_arranged_and_saved)
{
    const char *argv[] = { "desktop", "--selftest", "places" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn("desktop", argv, 3, NULL, &p), 0);
    KCHECK_EQ(finish(p, 60000), 0);
    KCHECK(!folder_has_prefix("/tmp", "desktop-selftest-"));
}

/*
 * Copies into the desktop (K261): `desktop --selftest jobs` - six at
 * once: four run, two wait; one called off while waiting, one while
 * running; the fifth starts only when one of the four has ended; each is
 * handed back once; a taken name gets "(2)"; a move.
 */
KTEST(desktop_copies_run_four_at_once_and_the_rest_wait)
{
    const char *argv[] = { "desktop", "--selftest", "jobs" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn("desktop", argv, 3, NULL, &p), 0);
    KCHECK_EQ(finish(p, 60000), 0);
    KCHECK(!folder_has_prefix("/tmp", "desktop-selftest-"));
}

/*
 * K193: a program's window that closes and opens again (Search out of
 * the tray) comes back where it was - `desktop --selftest windows`: by
 * title, at the size asked, fitted into a smaller screen, maximized ones
 * maximized, the oldest of a program's kept places replaced. And (audit
 * 15, r4 X10) a bare window never counts as hiding the one under it.
 */
KTEST(desktop_brings_a_window_back_where_it_closed)
{
    const char *argv[] = { "desktop", "--selftest", "windows" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn("desktop", argv, 3, NULL, &p), 0);
    KCHECK_EQ(finish(p, 60000), 0);
}

/*
 * Audit 15, r2 F4: the wallpaper is decoded by a worker thread -
 * `desktop --selftest wallpaper`: asking for it returns at once while the
 * worker is held (a slow file), the gradient shows until the picture is
 * ready, a second request cancels the first and wins, a missing or
 * damaged file leaves the gradient, stopping joins a held worker.
 */
KTEST(desktop_decodes_the_wallpaper_off_its_main_thread)
{
    const char *argv[] = { "desktop", "--selftest", "wallpaper" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn("desktop", argv, 3, NULL, &p), 0);
    KCHECK_EQ(finish(p, 60000), 0);
}

/*
 * Audit 15, r4 X5: the desktop's choices are saved after a burst, with a
 * short lock wait - `desktop --selftest saving`: 30 key repeats are one
 * save, a steady stream is still saved, a lock held by someone else costs
 * the main loop a short wait (not 3 s) and the change is kept and saved
 * once the lock is free. And K1321: the calendar's snoozed reminders kept
 * in desktop.conf, read back whole, late and damaged lines dropped.
 */
KTEST(desktop_saves_its_choices_after_a_burst_without_waiting_on_a_lock)
{
    const char *argv[] = { "desktop", "--selftest", "saving" };
    struct process *p = NULL;
    KCHECK_EQ(process_spawn("desktop", argv, 3, NULL, &p), 0);
    KCHECK_EQ(finish(p, 60000), 0);
    KCHECK(!folder_has_prefix("/tmp", "desktop-saving-"));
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
 * The five drags of dnd-source (the fifth, of 1000 paths, as the first). The target fills the screen (its frame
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
    for (int round = 1; round <= 5; round++) {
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

/* ------------------------------------------------ moving by the body -- */

#define MOVE_BODY_READY "/tmp/wmtest-move.ready"
#define MOVE_BODY_DONE  "/tmp/wmtest-move.done"
#define MOVE_BODY_COLOR 0x12AB34u       /* 0x00RRGGBB, as the framebuffer */

/* The top left pixel of MOVE_BODY_COLOR on the screen (false: none). */
static bool find_color(int32_t *x, int32_t *y)
{
    for (uint64_t row = 0; row < screen_height(); row++) {
        uint32_t *p = screen_framebuffer_row(row);
        for (uint64_t col = 0; p != NULL && col < screen_width(); col++)
            if ((p[col] & 0xFFFFFFu) == MOVE_BODY_COLOR) {
                *x = (int32_t)col;
                *y = (int32_t)row;
                return true;
            }
    }
    return false;
}

/*
 * K786, WM_MOVE_START (wm/protocol.h, MOVING BY THE BODY): `wmtest
 * move-body` asks to be moved with no press - its window stays where it
 * is - then asks again on this test's press in its contents: dragged
 * 150 x 90 pixels with the button held, the window lands exactly that
 * far away, the program got the release at once and none of the drag.
 */
KTEST(desktop_moves_a_window_by_its_body_only_while_the_person_holds_it)
{
    if (screen_width() < 800 || screen_height() < 600)
        return;
    vfs_unlink(MOVE_BODY_READY);
    vfs_unlink(MOVE_BODY_DONE);
    struct process *desktop = start_desktop();
    KCHECK(desktop != NULL);
    struct process *mover = start("wmtest", "move-body");
    bool ready = mover != NULL && wait_file(MOVE_BODY_READY, 20000);
    KCHECK(ready);
    thread_sleep_ms(500);
    int32_t x0 = -1, y0 = -1, x1 = -1, y1 = -1, x2 = -1, y2 = -1;
    bool seen = ready && find_color(&x0, &y0);
    KCHECK(seen);
    if (seen) {
        thread_sleep_ms(400);
        KCHECK(find_color(&x1, &y1) && x1 == x0 && y1 == y0);   /* no press: not moved */
        int32_t px = x0 + 100, py = y0 + 60;
        pointer_at(px, py);
        thread_sleep_ms(100);
        buttons(px, py, BUTTON_LEFT);
        thread_sleep_ms(300);           /* the program sees it and asks */
        glide(px, py, px + 150, py + 90);
        thread_sleep_ms(100);
        buttons(px + 150, py + 90, 0);
        thread_sleep_ms(400);
        KCHECK(find_color(&x2, &y2));
        kprintf("    the window: at (%d, %d), moved to (%d, %d)\n", x0, y0, x2, y2);
        KCHECK_EQ(x2, x0 + 150);
        KCHECK_EQ(y2, y0 + 90);
    }
    struct vfs_file *f;
    if (vfs_open(MOVE_BODY_DONE, FILE_WRITE | FILE_CREATE, &f) == 0)
        vfs_close(f);
    KCHECK_EQ(finish(mover, 20000), 0);
    stop_desktop(desktop);
    vfs_unlink(MOVE_BODY_READY);
    vfs_unlink(MOVE_BODY_DONE);
    KCHECK(!screen_console_detached());
}

/* ------------------------------------------- icons moved on the wallpaper -- */

#define PLACES_CONF "/config/desktop.conf"

/* Does `path`'s text contain `part`, within `ms`? */
static bool text_appears(const char *path, const char *part, uint64_t ms)
{
    for (uint64_t waited = 0;; waited += 100) {
        void *data;
        size_t size;
        bool found = false;
        if (vfs_read_whole(path, 64 * 1024, &data, &size) == 0) {
            char *text = kmalloc(size + 1);
            if (text != NULL) {
                memcpy(text, data, size);
                text[size] = '\0';
                found = strstr(text, part) != NULL;
                kfree(text);
            }
            kfree(data);
        }
        if (found || waited >= ms)
            return found;
        thread_sleep_ms(100);
    }
}

/* ------------------------------------------------------- live islands -- */

#define ISLAND_READY   "/tmp/wmtest-island.ready"
#define ISLAND_UPDATE  "/tmp/wmtest-island.update"
#define ISLAND_UPDATED "/tmp/wmtest-island.updated"
#define ISLAND_PRESSED "/tmp/wmtest-island.pressed"
#define ISLAND_SECOND  "/tmp/wmtest-island.second"
#define ISLAND_WIDTH   320              /* notify.c ISLAND_W_MIN: short texts */

static void islands_forget(void)
{
    vfs_unlink(ISLAND_READY);
    vfs_unlink(ISLAND_UPDATE);
    vfs_unlink(ISLAND_UPDATED);
    vfs_unlink(ISLAND_PRESSED);
    vfs_unlink(ISLAND_SECOND);
}

/* The screen's middle column, into `col` (h pixels). */
static void middle_column(uint32_t *col)
{
    uint64_t x = screen_width() / 2;
    for (uint64_t y = 0; y < screen_height(); y++) {
        uint32_t *row = screen_framebuffer_row(y);
        col[y] = row != NULL ? row[x] & 0xFFFFFFu : 0;
    }
}

static bool near_color(uint32_t a, uint32_t b)
{
    for (int shift = 0; shift < 24; shift += 8) {
        int d = (int)((a >> shift) & 0xFF) - (int)((b >> shift) & 0xFF);
        if (d > 6 || d < -6)
            return false;
    }
    return true;
}

/* The longest stretch of rows where the middle column differs from
 * `base` (gaps of up to 6 rows inside it allowed), once the screen has
 * stood still for 200 ms (an island's slide done): its first row and
 * length (0: nothing there). An island is 60 rows, its shadow a few
 * more. */
static int32_t island_band(const uint32_t *base, uint32_t *now, uint32_t *again, int32_t *top)
{
    int32_t h = (int32_t)screen_height();
    for (int tries = 0; tries < 20; tries++) {
        middle_column(now);
        thread_sleep_ms(200);
        middle_column(again);
        if (memcmp(now, again, (size_t)h * sizeof *now) == 0)
            break;
    }
    /* Runs of changed rows with gaps of at most 6 rows joined: inside an
     * island some rows can match what was behind them (a dark wallpaper
     * behind a dark island); a top panel's clock is further away. */
    int32_t best = 0, start = -1, last = -1;
    *top = -1;
    for (int32_t y = 0; y < h; y++) {
        if (near_color(again[y], base[y]))
            continue;
        if (start < 0 || y - last > 7)
            start = y;
        last = y;
        if (last - start + 1 > best) {
            best = last - start + 1;
            *top = start;
        }
    }
    return best;
}

/* Rows below the top panel (28 rows, its clock in the middle column:
 * the only thing there that may change on its own) where the settled
 * column (`again`, after island_band) is not `base`: 0 when an island
 * went whole - its shadow and its lowest rows too (a bleed left behind
 * shows here; review 3, L7). The rest of the middle column is the
 * wallpaper, drawn the same each time, and the pointer is at x = 10. */
#define PANEL_ROWS 30
static int32_t rows_left(const uint32_t *base, const uint32_t *again)
{
    int32_t h = (int32_t)screen_height(), n = 0;
    for (int32_t y = PANEL_ROWS; y < h; y++)
        n += !near_color(again[y], base[y]);
    return n;
}

/*
 * K1310 step 2, LIVE ISLANDS (wm/protocol.h; desktop/notify.c "LIVE
 * ISLANDS"): `wmtest islands` checks the library's refusals, then keeps
 * a reminder island with a "Go" button. Its island appears in the middle
 * (top or bottom, as the taskbar is), is changed in place - the same
 * rows, no slide - and this test's press on Go comes back to the program
 * as BUTTON 0 and then ENDED (a button ends a reminder; the program
 * checks the order). Then it keeps a busy progress island and is killed:
 * a program's islands go with it, so the screen's middle is as before.
 * Where Go is: the island is ISLAND_WIDTH wide for these short texts
 * (notify.c island_width), centred; its X is ISLAND_PAD + 28 from the
 * right edge, the pill (64, its least) 8 to the left of that
 * (button_rects): the pill's middle 84 pixels in from the right.
 */
KTEST(desktop_keeps_a_programs_live_island_and_sends_its_button_back)
{
    int32_t w = (int32_t)screen_width(), h = (int32_t)screen_height();
    if (w < 800 || h < 600)
        return;
    islands_forget();
    uint32_t *base = kmalloc((size_t)h * 3 * sizeof(uint32_t));
    KCHECK(base != NULL);
    uint32_t *now = base + h, *again = base + 2 * h;
    struct process *desktop = start_desktop();
    pointer_at(10, h / 2);                      /* away from where islands go */
    thread_sleep_ms(1500);
    middle_column(base);

    struct process *program = start("wmtest", "islands");
    bool ready = desktop != NULL && program != NULL && wait_file(ISLAND_READY, 20000);
    int32_t top = -1, top2 = -1;
    int32_t band = ready ? island_band(base, now, again, &top) : 0;
    kprintf("    the island: rows %d..%d\n", top, top + band - 1);

    /* changed in place: the same rows (and no slide in between) */
    struct vfs_file *f;
    if (vfs_open(ISLAND_UPDATE, FILE_WRITE | FILE_CREATE, &f) == 0)
        vfs_close(f);
    bool updated = ready && wait_file(ISLAND_UPDATED, 20000);
    thread_sleep_ms(400);                       /* past the redraw limit */
    int32_t band2 = updated ? island_band(base, now, again, &top2) : 0;
    bool in_place = band2 == band && top2 == top;
    kprintf("    updated: rows %d..%d\n", top2, top2 + band2 - 1);

    /* the person presses Go */
    if (band >= 40) {
        int32_t right = (w - ISLAND_WIDTH) / 2 + ISLAND_WIDTH;
        int32_t px = right - 84, py = top + band / 2 - 2;
        glide(10, h / 2, px, py);
        thread_sleep_ms(150);
        buttons(px, py, BUTTON_LEFT);
        thread_sleep_ms(100);
        buttons(px, py, 0);
        thread_sleep_ms(100);
        glide(px, py, 10, h / 2);
    }
    bool pressed = updated && wait_file(ISLAND_PRESSED, 20000) &&
                   text_appears(ISLAND_PRESSED, "ok", 1000);

    /* the busy progress island, then the program killed: it goes too */
    bool second = pressed && wait_file(ISLAND_SECOND, 40000) &&  /* (its 10 s rate window) */
                  text_appears(ISLAND_SECOND, "second", 1000);   /* not "failed" */
    int32_t band3 = second ? island_band(base, now, again, &top2) : 0;
    if (program != NULL)
        process_kill(program);
    int code = finish(program, 10000);
    thread_sleep_ms(1500);                      /* its island slides away */
    /* (the panel's clock, in the middle of a top panel, may have changed:
     * a run of its height, far below an island's 60 rows) */
    int32_t left = island_band(base, now, again, &top2);
    int32_t stale = rows_left(base, again);
    kprintf("    after the program died: the longest run of changed rows is %d, rows changed "
            "below the panel %d\n", left, stale);

    stop_desktop(desktop);
    kfree(base);
    islands_forget();
    KCHECK(desktop != NULL);
    KCHECK(ready);
    KCHECK(band >= 40 && band <= 100);
    KCHECK(updated);
    KCHECK(in_place);
    KCHECK(pressed);
    KCHECK(second);
    KCHECK(band3 >= 40);
    KCHECK(code != 0);                          /* killed, not ended by itself */
    KCHECK(left < 40);
    KCHECK(stale == 0);                         /* not a row of it left behind */
    KCHECK(!screen_console_detached());
}


/* ------------------------------------------------------ the media island -- */

#define MEDIA_READY "/tmp/wmtest-media.ready"
#define MEDIA_NEXT  "/tmp/wmtest-media.next"
#define MEDIA_KEY   "/tmp/wmtest-media.key"

static void media_forget(void)
{
    vfs_unlink(MEDIA_READY);
    vfs_unlink(MEDIA_NEXT);
    vfs_unlink(MEDIA_KEY);
}

/*
 * K1310 step 3, MEDIA SESSIONS (wm/protocol.h; desktop/media.c): `wmtest
 * media` plays a track. Its media island appears in the middle (top or
 * bottom, as the taskbar is) - compact, about 52 rows. The pointer resting
 * on it opens it (148 rows); this test's press on its Next comes back to
 * the program as NEXT from the island, and the program moves to the next
 * track. The play/pause key then comes back to it as PLAY_PAUSE from the
 * key. Then the program is killed: its session goes with it, so the
 * screen's middle is as before.
 * Where Next is: the opened island is 440 wide, centred; its controls'
 * column runs from 150 to 424 in, centred at 287; Next is 64 right of
 * that (351 in), 120 rows down from its top (media.c control_rect).
 */
KTEST(desktop_shows_a_programs_media_island_and_sends_its_controls_back)
{
    int32_t w = (int32_t)screen_width(), h = (int32_t)screen_height();
    if (w < 800 || h < 600)
        return;
    media_forget();
    uint32_t *base = kmalloc((size_t)h * 3 * sizeof(uint32_t));
    KCHECK(base != NULL);
    uint32_t *now = base + h, *again = base + 2 * h;
    struct process *desktop = start_desktop();
    pointer_at(10, h / 2);                      /* away from where islands go */
    thread_sleep_ms(1500);
    middle_column(base);

    struct process *program = start("wmtest", "media");
    bool ready = desktop != NULL && program != NULL && wait_file(MEDIA_READY, 20000);
    int32_t top = -1, top2 = -1;
    int32_t band = ready ? island_band(base, now, again, &top) : 0;
    kprintf("    the media island: rows %d..%d\n", top, top + band - 1);

    /* the pointer resting on it opens it */
    int32_t band2 = 0;
    if (band >= 40) {
        int32_t cy = top + band / 2;
        glide(10, h / 2, w / 2, cy);
        thread_sleep_ms(1200);                  /* its rest, its grow */
        band2 = island_band(base, now, again, &top2);
        kprintf("    opened: rows %d..%d\n", top2, top2 + band2 - 1);
        if (band2 >= 140) {
            /* Next's centre (media.c control_rect): the column (pad 16,
             * art 116, gap 18) + SKIP/2 + 4 + two CONTROL_GAPs = 274; the
             * volume slider (K1371) starts at 326, where Next used to be. */
            int32_t px = (w - 440) / 2 + 274, py = top2 + 120;
            glide(w / 2, cy, px, py);
            thread_sleep_ms(150);
            buttons(px, py, BUTTON_LEFT);
            thread_sleep_ms(100);
            buttons(px, py, 0);
            thread_sleep_ms(100);
            glide(px, py, 10, h / 2);
        }
    }
    bool next = ready && wait_file(MEDIA_NEXT, 20000) && text_appears(MEDIA_NEXT, "ok", 1000);

    /* the person's play/pause key: to the session */
    if (next)
        key(KEY_MEDIA_PLAY_PAUSE);
    bool keyed = next && wait_file(MEDIA_KEY, 20000) && text_appears(MEDIA_KEY, "ok", 1000);
    thread_sleep_ms(800);                       /* back to compact, paused */
    int32_t band3 = keyed ? island_band(base, now, again, &top2) : 0;

    if (program != NULL)
        process_kill(program);
    int code = finish(program, 10000);
    thread_sleep_ms(1500);
    int32_t left = island_band(base, now, again, &top2);
    int32_t stale = rows_left(base, again);
    kprintf("    after the program died: the longest run of changed rows is %d, rows changed "
            "below the panel %d\n", left, stale);

    stop_desktop(desktop);
    kfree(base);
    media_forget();
    KCHECK(desktop != NULL);
    KCHECK(ready);
    KCHECK(band >= 40 && band <= 80);
    KCHECK(band2 >= 140 && band2 <= 180);
    KCHECK(next);
    KCHECK(keyed);
    KCHECK(band3 >= 40);                        /* paused: still shown */
    KCHECK(code != 0);                          /* killed, not ended by itself */
    KCHECK(left < 40);
    KCHECK(stale == 0);                         /* not a row of it left behind */
    KCHECK(!screen_console_detached());
}

static void put_text(const char *path, const char *text)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
        vfs_write(f, text, strlen(text));
        vfs_close(f);
    }
    vfs_chown(path, UID_USER, GID_USERS);
}

/* The middle of grid cell (column, row) on the screen: the Pantheon
 * layout's work area starts under its 28-pixel panel; the grid 10 pixels
 * in, cells of 86 x 92 (icons.c). */
static int32_t cell_x(int column)
{
    return 10 + column * 86 + 43;
}

static int32_t cell_y(int row)
{
    return 28 + 10 + row * 92 + 46;
}

/*
 * K260 on a real desktop, as ktuser (a home, a Desktop folder, their own
 * /config): two files in ~/Desktop stand sorted at (0,0) and (0,1). The
 * first is dragged with this test's pointer to cell (3,1) and let go on
 * the wallpaper: it is NOT moved as a file (it is still in ~/Desktop),
 * and desktop.conf's [icons] now holds both icons' cells, the dragged
 * one where it was dropped. Then a third file is made and the second icon
 * moved a cell down: the new icon takes the first free cell, (0,0), and
 * is saved there too. (The rules themselves are checked
 * by `desktop --selftest places`.)
 */
KTEST(desktop_icons_dragged_on_the_wallpaper_stay_there)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    char home[FILE_PATH_MAX], folder[FILE_PATH_MAX], a[FILE_PATH_MAX], b[FILE_PATH_MAX],
        c[FILE_PATH_MAX];
    KCHECK_EQ(homes_session_begin("ktuser", UID_USER, home), 0);
    ksnprintf(folder, sizeof folder, "%s/Desktop", home);
    ksnprintf(a, sizeof a, "%s/ktplace-a.txt", folder);
    ksnprintf(b, sizeof b, "%s/ktplace-b.txt", folder);
    ksnprintf(c, sizeof c, "%s/ktplace-c.txt", folder);
    /* ktuser's settings as they were, to put back. */
    void *before = NULL;
    size_t before_size = 0;
    bool had_conf = vfs_read_whole(PLACES_CONF, 64 * 1024, &before, &before_size) == 0;
    bool made_folder = vfs_mkdir(folder) == 0;
    vfs_chown(folder, UID_USER, GID_USERS);
    put_text(PLACES_CONF, "[layout]\nstyle = \"pantheon\"\n");
    put_text(a, "a\n");
    put_text(b, "b\n");

    struct process *desktop = NULL;
    static const char *const argv[] = { "desktop" };
    input_reset_state();
    held = 0;
    struct cred who = CRED_USER;
    bool started = process_spawn_as("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &who,
                                    &desktop) == 0;
    for (int i = 0; started && i < 200; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    thread_sleep_ms(1000);              /* its first frame, the icons read */

    /* (0,0) -> (3,1), let go on the wallpaper. */
    pointer_at(cell_x(0), cell_y(0));
    thread_sleep_ms(100);
    buttons(cell_x(0), cell_y(0), BUTTON_LEFT);
    thread_sleep_ms(100);
    glide(cell_x(0), cell_y(0), cell_x(3), cell_y(1));
    thread_sleep_ms(300);
    buttons(cell_x(3), cell_y(1), 0);
    bool dragged_saved = started && text_appears(PLACES_CONF, "\"3,1,ktplace-a.txt\"", 5000);
    bool other_saved = text_appears(PLACES_CONF, "\"0,1,ktplace-b.txt\"", 1000);
    bool still_there = file_exists(a) && file_exists(b);

    /* A new file, made by someone else (here, through the VFS): the
     * desktop's own look at the folder's time every 2 s notices it
     * (K315: FAT didn't change a folder's time when an entry was made in
     * it), and the new icon takes the first free cell, (0,0), and is
     * saved there. Then the second icon moved (0,1) -> (0,2). */
    put_text(c, "c\n");
    bool new_saved = started && text_appears(PLACES_CONF, "\"0,0,ktplace-c.txt\"", 8000);
    pointer_at(cell_x(0), cell_y(1));
    thread_sleep_ms(100);
    buttons(cell_x(0), cell_y(1), BUTTON_LEFT);
    thread_sleep_ms(100);
    glide(cell_x(0), cell_y(1), cell_x(0), cell_y(2));
    thread_sleep_ms(300);
    buttons(cell_x(0), cell_y(2), 0);
    bool second_saved = started && text_appears(PLACES_CONF, "\"0,2,ktplace-b.txt\"", 5000);
    bool new_stays = started && text_appears(PLACES_CONF, "\"0,0,ktplace-c.txt\"", 1000);

    stop_desktop(started ? desktop : NULL);
    vfs_unlink(a);
    vfs_unlink(b);
    vfs_unlink(c);
    if (made_folder)
        vfs_rmdir(folder);
    if (had_conf) {
        struct vfs_file *f;
        if (vfs_open(PLACES_CONF, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) == 0) {
            vfs_write(f, before, before_size);
            vfs_close(f);
        }
        kfree(before);
    } else {
        vfs_unlink(PLACES_CONF);
    }
    homes_session_begin("root", UID_ROOT, home);    /* the tests' own session again */
    KCHECK(started);
    KCHECK(dragged_saved);              /* where it was dropped */
    KCHECK(other_saved);                /* every shown icon's cell */
    KCHECK(still_there);                /* a move on the wallpaper, not of the file */
    KCHECK(new_saved);                  /* noticed by itself; around the placed ones */
    KCHECK(second_saved);               /* one step down */
    KCHECK(new_stays);
    KCHECK(!screen_console_detached());
}
