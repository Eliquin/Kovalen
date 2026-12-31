/*
 * app_selftest_test.c - the app test runner (docs/APPS-SDK.md section 3):
 * apps from other repositories, tested the way they will be used, through
 * nothing but what any app has - its package, the installer, its own
 * program and the desktop. No code of an app's is compiled into Kovalen.
 *
 * For every package in the host disk's Kovalen/extapps (tests/run-tests.sh
 * puts there what TEST_KAPPS lists - Kovalen-apps' `make test-APP`; none:
 * nothing to do):
 *   1. `install PACKAGE` as root, into an apps folder of the test's own
 *      (test/app_install.h), as the owner would;
 *   2. its app.conf's `selftest` line run, installed - the program found by
 *      its name like any installed app's - with the desktop up when there
 *      is a screen; it must exit 0. As root: the test disk's Kovalen folder
 *      (the clips) is root's;
 *   3. while it runs, the SCREEN PROBE: an app may ask whether what it
 *      drew is on the screen. It writes lines "X Y RRGGBB" (screen
 *      coordinates, at most PROBE_LINES) to PROBE_DIR/probe (written as
 *      probe.new and renamed); this runner looks at the screen - the
 *      framebuffer the desktop composes into - for up to a second and
 *      writes PROBE_DIR/answer: "ok", or "different X Y: RRGGBB" for the
 *      first pixel that is not; the probe is removed. Each probe that is
 *      not "ok" fails the test too, whatever the app's exit code;
 *   4. `uninstall NAME`: its folder is gone; everything put back.
 * An app without a selftest line is installed and uninstalled only.
 */
#include <stdint.h>
#include "proc/process.h"
#include "proc/port.h"
#include "proc/cred.h"
#include "sched/thread.h"
#include "drivers/timer.h"
#include "drivers/screen.h"
#include "input/input.h"
#include "fs/vfs.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/path_join.h"
#include "test/ktest.h"
#include "test/app_install.h"
#include "net/netaccess.h"

#define INSTALLED       "/InstalledApps"
#define OUT             "/tmp/app-selftest.out"
#define PROBE_DIR       "/tmp/selftest-screen"
#define PROBE_FILE      PROBE_DIR "/probe"
#define ANSWER_FILE     PROBE_DIR "/answer"
#define PROBE_LINES     16
#define SELFTEST_MS     (30 * 60 * 1000)    /* one app's self-test, at most (QEMU) */
#define ARGS_MAX        16

/* ------------------------------------------------------------ helpers -- */

static uint32_t held;

static void pointer_at(int32_t x, int32_t y)
{
    uint64_t w = screen_width(), h = screen_height();
    uint32_t range = (uint32_t)((w - 1) * (h - 1));
    input_report_position((uint32_t)((uint64_t)x * (h - 1)), (uint32_t)((uint64_t)y * (w - 1)),
                          range, 0, held);
    thread_sleep_ms(15);
}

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

static uint32_t pixel_at(uint64_t x, uint64_t y)
{
    uint32_t *row = screen_framebuffer_row(y);
    return row != NULL ? row[x] & 0xFFFFFF : 0xFFFFFFFF;
}

/* argv as root, its output in OUT. */
static struct process *start(const char *const *argv, size_t argc)
{
    struct vfs_file *log = NULL;
    if (vfs_open(OUT, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &log) < 0)
        return NULL;
    struct spawn_std std = { 0 };
    std.object[1] = &log->object;
    std.object[2] = &log->object;
    std.rights[1] = RIGHT_WRITE;
    std.rights[2] = RIGHT_WRITE;
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    int err = process_spawn_with(argv[0], argv, argc, NULL, "/", 0, &root, &std, &p);
    vfs_close(log);
    if (err < 0)
        kprintf("app selftest: %s does not start: %d\n", argv[0], err);
    return err < 0 ? NULL : p;
}

/* OUT into the log, then removed. */
static void show_output(const char *who)
{
    void *data = NULL;
    size_t size = 0;
    vfs_read_whole(OUT, 4 << 20, &data, &size);
    kprintf("%s said:\n", who);
    char chunk[257];
    for (size_t at = 0; data != NULL && at < size; at += 256) {
        size_t n = size - at < 256 ? size - at : 256;
        memcpy(chunk, (const char *)data + at, n);
        chunk[n] = 0;
        kprintf("%s", chunk);
    }
    kfree(data);
    vfs_unlink(OUT);
}

/* A whole small file as text (at most size - 1 bytes); false if absent. */
static bool read_text(const char *path, char *out, size_t size)
{
    void *data = NULL;
    size_t n = 0;
    if (vfs_read_whole(path, size - 1, &data, &n) < 0)
        return false;
    memcpy(out, data, n);
    out[n] = 0;
    kfree(data);
    return true;
}

static bool write_text(const char *path, const char *text)
{
    struct vfs_file *f;
    if (vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE, &f) < 0)
        return false;
    size_t n = strlen(text);
    long wrote = vfs_write(f, text, n);
    vfs_close(f);
    return wrote == (long)n;
}

static const char *number(const char *p, uint64_t *out, unsigned base, int max_digits)
{
    uint64_t v = 0;
    int digits = 0;
    for (; digits < max_digits; digits++, p++) {
        int d = *p >= '0' && *p <= '9' ? *p - '0'
              : base == 16 && *p >= 'a' && *p <= 'f' ? *p - 'a' + 10
              : base == 16 && *p >= 'A' && *p <= 'F' ? *p - 'A' + 10 : -1;
        if (d < 0)
            break;
        v = v * base + (uint64_t)d;
    }
    *out = v;
    return digits > 0 ? p : NULL;
}

/* ----------------------------------------------------- the screen probe -- */

/* Answers a probe if there is one; false if one was wrong (or not one). */
static bool answer_probe(int *probes)
{
    char text[PROBE_LINES * 32];
    if (!read_text(PROBE_FILE, text, sizeof text))
        return true;
    vfs_unlink(PROBE_FILE);
    (*probes)++;
    char answer[96] = "ok\n";
    const char *p = text;
    int lines = 0;
    while (*p != 0) {
        uint64_t x, y, rgb;
        const char *q = number(p, &x, 10, 6);
        q = q != NULL && *q == ' ' ? number(q + 1, &y, 10, 6) : NULL;
        q = q != NULL && *q == ' ' ? number(q + 1, &rgb, 16, 6) : NULL;
        if (q == NULL || (*q != '\n' && *q != 0) || ++lines > PROBE_LINES ||
            x >= screen_width() || y >= screen_height()) {
            ksnprintf(answer, sizeof answer, "not understood: line %d\n", lines + 1);
            break;
        }
        /* The desktop composes on its own clock: give it a few frames. */
        uint32_t seen = 0xFFFFFFFF;
        for (int tries = 0; tries < 50 && seen != (uint32_t)rgb; tries++) {
            seen = pixel_at(x, y);
            if (seen != (uint32_t)rgb)
                thread_sleep_ms(20);
        }
        if (seen != (uint32_t)rgb) {
            ksnprintf(answer, sizeof answer, "different %d %d: %06x\n", (int)x, (int)y,
                      (unsigned)seen);
            break;
        }
        p = *q == '\n' ? q + 1 : q;
    }
    if (lines == 0 && strcmp(answer, "ok\n") == 0)
        ksnprintf(answer, sizeof answer, "not understood: no pixels\n");
    kprintf("app selftest: screen probe %d: %s", *probes, answer);
    write_text(ANSWER_FILE ".new", answer);
    vfs_rename(ANSWER_FILE ".new", ANSWER_FILE);
    return strcmp(answer, "ok\n") == 0;
}

/* ------------------------------------------------------------ one app -- */

/* The one app in /InstalledApps (a fresh apps folder per package). */
static bool installed_name(char *name, size_t size)
{
    struct vfs_file *dir;
    if (vfs_open(INSTALLED, FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return false;
    struct file_entry entry;
    bool found = false;
    while (!found && vfs_readdir(dir, &entry) == 1) {
        char conf[FILE_PATH_MAX];
        struct file_info info;
        ksnprintf(conf, sizeof conf, INSTALLED "/%s/app.conf", entry.name);
        if (entry.type == FILE_TYPE_DIR && vfs_stat(conf, &info) == 0) {
            ksnprintf(name, size, "%s", entry.name);
            found = true;
        }
    }
    vfs_close(dir);
    return found;
}

/* app.conf's selftest line, split at spaces (the installer allowed only
 * plain words: appconf.h); 0 words if there is none. */
static size_t selftest_line(const char *name, char *line, size_t size, const char **argv)
{
    static char conf[4097];             /* not on the 16 KiB kernel stack */
    char path[FILE_PATH_MAX];
    ksnprintf(path, sizeof path, INSTALLED "/%s/app.conf", name);
    if (!read_text(path, conf, sizeof conf))
        return 0;
    line[0] = 0;
    for (const char *p = conf; *p != 0;) {
        const char *end = p;
        while (*end != 0 && *end != '\n')
            end++;
        const char *q = p;
        while (q < end && (*q == ' ' || *q == '\t'))
            q++;
        if ((size_t)(end - q) > 8 && memcmp(q, "selftest", 8) == 0) {
            q += 8;
            while (q < end && (*q == ' ' || *q == '\t'))
                q++;
            if (q < end && *q == '=') {
                q++;
                while (q < end && (*q == ' ' || *q == '\t'))
                    q++;
                size_t n = (size_t)(end - q);
                while (n > 0 && (q[n - 1] == ' ' || q[n - 1] == '\t'))
                    n--;
                if (n < size) {
                    memcpy(line, q, n);
                    line[n] = 0;
                }
            }
        }
        p = *end != 0 ? end + 1 : end;
    }
    size_t argc = 0;
    for (char *p = line; *p != 0 && argc < ARGS_MAX;) {
        while (*p == ' ')
            *p++ = 0;
        if (*p == 0)
            break;
        argv[argc++] = p;
        while (*p != 0 && *p != ' ')
            p++;
    }
    return argc;
}

/* The selftest, with the desktop when there is a screen; its exit code
 * (-99999: hung). *probes_ok false if a probe was answered "not ok". */
static int run_selftest(const char *const *argv, size_t argc, int *probes, bool *probes_ok)
{
    vfs_mkdir(PROBE_DIR);
    vfs_unlink(PROBE_FILE);
    vfs_unlink(ANSWER_FILE);
    struct process *desktop = screen_width() != 0 ? start_desktop() : NULL;
    if (desktop != NULL)
        pointer_at(4, (int32_t)screen_height() - 4);    /* the pointer out of the way */
    struct process *p = start(argv, argc);
    int code = -1;
    if (p != NULL) {
        code = -99999;
        uint64_t deadline = timer_uptime_ms() + SELFTEST_MS;
        for (;;) {
            if (!answer_probe(probes))
                *probes_ok = false;
            if (process_wait(p, &code, false, timer_deadline_ms(50)) == 0)
                break;
            if (timer_uptime_ms() >= deadline) {
                kprintf("app selftest: %s did not finish in %d minutes: stopped\n", argv[0],
                        SELFTEST_MS / 60000);
                process_kill(p);
                process_wait(p, &code, false, WAIT_FOREVER);
                code = -99999;
                break;
            }
        }
        process_release(p);
    }
    stop_desktop(desktop);
    vfs_unlink(PROBE_FILE);
    vfs_unlink(ANSWER_FILE);
    vfs_rmdir(PROBE_DIR);
    return code;
}

/* One package, start to end; false (and said why) if any step failed. */
static bool test_package(const char *path)
{
    kprintf("app selftest: %s\n", path);
    struct ktest_app_env env;
    if (ktest_app_setup(&env) != 0) {
        kprintf("app selftest: no apps folder for the test\n");
        return false;
    }
    bool ok = false;
    char name[FILE_NAME_MAX] = "";
    int installed = ktest_app_install(path);
    if (installed != 0) {
        kprintf("app selftest: %s was not installed (exit %d)\n", path, installed);
    } else if (!installed_name(name, sizeof name)) {
        kprintf("app selftest: installed, but no app folder in " INSTALLED "\n");
    } else {
        char line[128];
        const char *argv[ARGS_MAX];
        size_t argc = selftest_line(name, line, sizeof line, argv);
        int code = 0, probes = 0;
        bool probes_ok = true;
        if (argc == 0) {
            kprintf("app selftest: %s has no selftest line: installed and uninstalled only\n",
                    name);
        } else {
            code = run_selftest(argv, argc, &probes, &probes_ok);
            show_output(argv[0]);
            kprintf("app selftest: %s: exit %d, %d screen probe%s%s\n", name, code, probes,
                    probes == 1 ? "" : "s", probes_ok ? "" : ", NOT ALL ON THE SCREEN");
        }
        int uninstalled = ktest_app_uninstall(name);
        char folder[FILE_PATH_MAX];
        struct file_info info;
        ksnprintf(folder, sizeof folder, INSTALLED "/%s", name);
        bool gone = vfs_stat(folder, &info) != 0;
        if (uninstalled != 0 || !gone)
            kprintf("app selftest: uninstall %s: exit %d, %s\n", name, uninstalled,
                    gone ? "its folder gone" : "ITS FOLDER LEFT");
        ok = code == 0 && probes_ok && uninstalled == 0 && gone;
    }
    ktest_app_teardown(&env);
    return ok;
}

/* At most this many packages are tested in one run. Kovalen-apps has about
 * a dozen today; 64 leaves room and keeps the path list at 16 KiB (heap,
 * one run at a time). A disk with more fails the test, loudly - never a
 * package passed over without a word (it once stopped at 8 and said
 * nothing about the rest). Raise it when the apps outgrow it. */
#define PACKAGES_MAX    64

/* What test_every_package found and did. */
struct package_run {
    bool listed;            /* the packages folder was there and read whole */
    int  count;             /* packages tested                               */
    int  failed;            /* of those, failed                              */
    int  untested;          /* packages found but NOT tested: beyond
                             * PACKAGES_MAX, or a path too long to build     */
};

/* The packages (*.kapp, not folders) in `folder` into paths (room for
 * `max`): how many were put there, or a negative error when the folder
 * cannot be opened. The whole folder is read, so every package is counted:
 * those beyond `max`, or whose path does not fit, go into *untested with
 * a line in the log each. A folder that cannot be read to its end is an
 * error, as is one that cannot be opened. */
static int list_packages(const char *folder, char (*paths)[FILE_PATH_MAX], int max,
                         int *untested)
{
    *untested = 0;
    struct vfs_file *dir;
    int err = vfs_open(folder, FILE_READ | FILE_DIRECTORY, &dir);
    if (err < 0)
        return err;
    int count = 0, more;
    struct file_entry entry;
    while ((more = vfs_readdir(dir, &entry)) == 1) {
        size_t n = strlen(entry.name);
        if (entry.type == FILE_TYPE_DIR || n <= 5 || strcmp(entry.name + n - 5, ".kapp") != 0)
            continue;
        if (count >= max) {
            kprintf("app selftest: NOT TESTED: %s (more than %d packages; raise "
                    "PACKAGES_MAX)\n", entry.name, max);
            (*untested)++;
        } else if (path_join(paths[count], FILE_PATH_MAX, "%s/%s", folder, entry.name) != 0) {
            kprintf("app selftest: NOT TESTED: %s (its path is too long)\n", entry.name);
            (*untested)++;
        } else {
            count++;
        }
    }
    vfs_close(dir);
    return more < 0 ? more : count;
}

/* Every package on the test disk through test_package. run->listed is
 * false when there are none (TEST_KAPPS) - nothing to do, not a failure.
 * A folder that cannot be read to its end, or memory for the list that
 * cannot be had, counts as a failed run (failed > 0). */
static void test_every_package(struct package_run *run)
{
    *run = (struct package_run){ 0 };
    struct file_info info;
    if (vfs_stat(KTEST_APPS_DIR, &info) != 0) {
        kprintf("app selftest: no packages (TEST_KAPPS): nothing to test\n");
        return;
    }
    run->listed = true;
    char (*paths)[FILE_PATH_MAX] = kmalloc(PACKAGES_MAX * sizeof *paths);
    if (!paths) {
        kprintf("app selftest: FAILED: no memory for the list of packages\n");
        run->failed = 1;
        return;
    }
    int count = list_packages(KTEST_APPS_DIR, paths, PACKAGES_MAX, &run->untested);
    if (count < 0) {
        kprintf("app selftest: FAILED: reading " KTEST_APPS_DIR ": error %d\n", count);
        kfree(paths);
        run->failed = 1;
        return;
    }
    for (int i = 0; i < count; i++)
        if (!test_package(paths[i]))
            run->failed++;
    kfree(paths);
    run->count = count;
    kprintf("app selftest: %d of %d package%s passed", count - run->failed, count,
            count == 1 ? "" : "s");
    if (run->untested > 0)
        kprintf("; %d MORE NOT TESTED", run->untested);
    kprintf("\n");
}

/* The run's verdict as a test: every package found was tested and passed. */
static void check_package_run(struct ktest_context *ktest_ctx, const struct package_run *run)
{
    if (run->untested > 0) {
        ktest_fail(ktest_ctx, __FILE__, __LINE__,
                   "%d package(s) in " KTEST_APPS_DIR " not tested (limit %d, or a path "
                   "too long): raise PACKAGES_MAX in app_selftest_test.c",
                   run->untested, PACKAGES_MAX);
        return;
    }
    KCHECK_EQ(run->failed, 0);
}

KTEST(app_packages_install_selftest_and_uninstall)
{
    struct package_run run;
    test_every_package(&run);
    check_package_run(ktest_ctx, &run);
    /* Nothing tested is no pass (audit 13): a SKIP in the summary. */
    if (run.count == 0 && run.untested == 0 && run.failed == 0)
        KSKIP("no packages on the host disk (TEST_KAPPS)");
}

/* The runner's own listing: packages past the limit are counted as not
 * tested, never passed over (it once stopped at 8 without a word); folders
 * and other files are not packages. A folder of its own in /tmp, with a
 * limit of 2 and three packages. */
#define LIST_DIR "/tmp/app-selftest-list"
KTEST(app_runner_counts_the_packages_it_cannot_test)
{
    static const char *const files[] = { "a.kapp", "b.kapp", "c.kapp", "notes.txt", ".kapp" };
    char path[FILE_PATH_MAX];
    KCHECK_EQ(vfs_mkdir(LIST_DIR), 0);
    KCHECK_EQ(vfs_mkdir(LIST_DIR "/folder.kapp"), 0);
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        struct vfs_file *f;
        KCHECK_EQ(path_join(path, sizeof path, LIST_DIR "/%s", files[i]), 0);
        KCHECK_EQ(vfs_open(path, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE, &f), 0);
        vfs_close(f);
    }
    char paths[3][FILE_PATH_MAX];          /* 768 bytes: on the test's stack */
    int untested = -1;
    int count = list_packages(LIST_DIR, paths, 2, &untested);
    int all_untested = -1;
    int all = list_packages(LIST_DIR, paths, 2 + 1, &all_untested);
    int none_untested = -1;
    int missing = list_packages(LIST_DIR "/none", paths, 2, &none_untested);
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        KCHECK_EQ(path_join(path, sizeof path, LIST_DIR "/%s", files[i]), 0);
        KCHECK_EQ(vfs_unlink(path), 0);
    }
    KCHECK_EQ(vfs_rmdir(LIST_DIR "/folder.kapp"), 0);
    KCHECK_EQ(vfs_rmdir(LIST_DIR), 0);
    KCHECK_EQ(count, 2);
    KCHECK_EQ(untested, 1);                 /* the third package: counted   */
    KCHECK_EQ(all, 3);                      /* room for all: all listed     */
    KCHECK_EQ(all_untested, 0);
    KCHECK(missing < 0);                    /* no folder: an error          */
    KCHECK(strncmp(paths[0], LIST_DIR "/", sizeof LIST_DIR) == 0);
}

/* Offline first (docs/AI.md P5; G7): with the network switched off
 * (net/netaccess.h) the desktop starts and every app installs, passes its
 * self-test and uninstalls, as with it on. */
KTEST(app_packages_and_the_desktop_work_with_the_network_off)
{
    KCHECK_EQ(netaccess_set_off(true), 0);
    struct package_run run;
    test_every_package(&run);
    KCHECK_EQ(netaccess_set_off(false), 0);
    check_package_run(ktest_ctx, &run);
}
