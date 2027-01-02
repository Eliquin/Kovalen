/*
 * notepad_test.c - runs Notepad's own self-test as part of the kernel tests.
 *
 * Notepad (user/programs/notepad) keeps its editing core - the gap buffer
 * and line index, the document with undo, loading and the safe save - in
 * files that don't draw anything, and `notepad --selftest` checks all of
 * it from inside user mode: thousands of random edits against a reference,
 * line endings round-tripping byte for byte, a save failing at each step
 * without harming the old file, out of memory at every allocation...
 * (see user/programs/notepad/selftest.c for the full list).
 *
 * Here we only start it and check that it ends with exit code 0. It also
 * checks, for free, that the program loads at all: an ELF that fails to
 * start would give a spawn error instead.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/programs.h"
#include "test/ktest.h"
#include "fs/vfs.h"
#include "proc/port.h"
#include "proc/signal.h"
#include "abi/signal.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/string.h"

/* Start a program (from the kernel) and wait for its exit code. Returns
 * the exit code, or the spawn error (which are all > -100). The same
 * helper as in proc_test.c. */
static int run(const char *program, const char *const *argv, size_t argc)
{
    struct process *p;
    int err = process_spawn(program, argv, argc, NULL, &p);
    if (err < 0)
        return err;
    int code;
    process_wait(p, &code, false, WAIT_FOREVER);
    process_release(p);
    return code;
}

#define RUN(...) ({                                                          \
    const char *run_argv_[] = { __VA_ARGS__ };                               \
    run(run_argv_[0], run_argv_, sizeof run_argv_ / sizeof run_argv_[0]);    \
})

KTEST(notepad_program_is_installed)
{
    const void *image;
    size_t size;
    KCHECK(program_find("notepad", &image, &size));
}

KTEST(notepad_editing_core_passes_its_self_test)
{
    /* With the host disk there, its reference pictures are saved for a
     * person to see (user/include/golden.h; tests/run-tests.sh). */
    if (vfs_mounted_at("/disk") != NULL)
        KCHECK_EQ(RUN("notepad", "--selftest", "--golden-out", "/disk/Kovalen Golden"), 0);
    else
        KCHECK_EQ(RUN("notepad", "--selftest"), 0);
}

/*
 * Audit 18 H1: the shutdown and Task Manager's End send SIGTERM, which
 * used to end Notepad at once - typing since the last recovery write
 * (up to ~15 s of it, or an untitled document's all) was lost with no
 * question. Now (kui 1.15, kui_on_terminate) Notepad writes its recovery
 * file at once and whole, and ends. `notepad --selftest terminate DIR`
 * is the real window with typed, unsaved text and no recovery write on
 * the way; once its loop runs (DIR/ready) we send SIGTERM. Exit code 0,
 * DIR/terminated, and a recovery file in DIR holding the text - before
 * the fix the program was killed (EXIT_KILLED) and DIR had no file.
 */
#define TERMINATE_DIR "/tmp/notepad-terminate"

static bool exists(const char *path)
{
    struct file_info info;
    return vfs_stat(path, &info) == 0;
}

/* The recovery file Notepad left in TERMINATE_DIR holds `text`? */
static bool recovery_holds(const char *text)
{
    struct vfs_file *dir = NULL;
    if (vfs_open(TERMINATE_DIR, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return false;
    struct file_entry entry;
    bool found = false;
    while (!found && vfs_readdir(dir, &entry) > 0) {
        size_t n = strlen(entry.name);
        if (n < 9 || strcmp(entry.name + n - 9, ".recovery") != 0)
            continue;
        char path[FILE_PATH_MAX];
        ksnprintf(path, sizeof path, "%s/%s", TERMINATE_DIR, entry.name);
        void *data = NULL;
        size_t size = 0;
        if (vfs_read_whole(path, 4096, &data, &size) == 0) {
            const char *magic = "KOVALEN-NOTEPAD-RECOVERY 2\n";
            size_t t = strlen(text), m = strlen(magic);
            found = size >= m + t && memcmp(data, magic, m) == 0 &&
                    memcmp((const char *)data + size - t, text, t) == 0;
            kfree(data);
        }
        vfs_unlink(path);
    }
    vfs_close(dir);
    return found;
}

KTEST(notepad_keeps_unsaved_text_when_ended_from_outside)
{
    if (screen_width() == 0)
        return;                         /* no screen on this machine */
    (void)vfs_mkdir(TERMINATE_DIR);
    vfs_unlink(TERMINATE_DIR "/ready");
    vfs_unlink(TERMINATE_DIR "/terminated");
    static const char *const desktop_argv[] = { "desktop" };
    struct process *desktop;
    KCHECK_EQ(process_spawn_flags("desktop", desktop_argv, 1, NULL, "/", SPAWN_FOREGROUND,
                                  &desktop), 0);
    if (desktop == NULL)
        return;
    for (int i = 0; i < 200; i++) {     /* until it publishes its port */
        struct port *port = port_lookup("desktop");
        if (port != NULL) {
            kobject_put(&port->object);
            break;
        }
        thread_sleep_ms(50);
    }
    static const char *const argv[] = { "notepad", "--selftest", "terminate", TERMINATE_DIR };
    struct process *app = NULL;
    KCHECK_EQ(process_spawn("notepad", argv, 4, NULL, &app), 0);
    int code = -1;
    if (app != NULL) {
        for (int i = 0; i < 400 && !exists(TERMINATE_DIR "/ready"); i++)
            thread_sleep_ms(50);
        KCHECK(exists(TERMINATE_DIR "/ready"));
        KCHECK_EQ(signal_send_kernel(app, SIGTERM, 0), 0);
        if (process_wait(app, &code, false, timer_deadline_ms(15000)) != 0) {
            process_kill(app);
            process_wait(app, &code, false, WAIT_FOREVER);
            code = -1;
        }
        process_release(app);
    }
    if (code != 0)
        kprintf("notepad --selftest terminate: exit code %d (EXIT_KILLED is %d)\n", code,
                EXIT_KILLED);
    KCHECK_EQ(code, 0);
    KCHECK(exists(TERMINATE_DIR "/terminated"));
    KCHECK(recovery_holds("Typed just before the shutdown, never saved.\n"));
    process_kill(desktop);
    int desktop_code;
    process_wait(desktop, &desktop_code, false, timer_deadline_ms(5000));
    process_set_foreground(0);
    process_release(desktop);
    vfs_unlink(TERMINATE_DIR "/ready");
    vfs_unlink(TERMINATE_DIR "/terminated");
    vfs_rmdir(TERMINATE_DIR);
}
