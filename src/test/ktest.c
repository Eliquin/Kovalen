/*
 * ktest.c - the test runner: picks the tests (boot options), runs them one
 * by one, puts back what a failed test left (CPU state, the account, test
 * switches, programs), watches for a test that never ends, and reports
 * through QEMU's exit port. See ktest.h.
 */
#include <stdarg.h>
#include <stdbool.h>
#include "test/ktest.h"
#include "drivers/acpi/aml.h"
#include "proc/cred.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/cpu.h"
#include "sched/preempt.h"
#include "lib/panic.h"
#include "fs/storage.h"
#include "mm/pmm.h"
#include "mm/kheap.h"
#include "lib/kprintf.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "arch/x86_64/io.h"
#include "boot/boot_info.h"
#include "lib/string.h"
#include "block/block.h"
#include "sched/thread.h"
#include "mm/page_cache.h"
#include "mm/user_memory.h"
#include "proc/process.h"
#include "proc/accounts.h"
#include "fs/vfs.h"
#include "security/security.h"
#include "security/apps.h"
#include "arch/x86_64/stacktrace.h"
#include "arch/x86_64/probe.h"
#include "sched/wait.h"
#include "abi/syscall.h"

/* The list of test pointers, collected by the linker (see linker.ld). */
extern const struct ktest *const __kernel_tests_start[];
extern const struct ktest *const __kernel_tests_end[];

/*
 * QEMU's "isa-debug-exit" device (enabled by tests/run-tests.sh) listens on
 * this port. Writing value V makes QEMU exit with status (V << 1) | 1.
 * On VMware or real hardware nothing is there and the write is ignored.
 */
#define QEMU_EXIT_PORT    0xF4
#define QEMU_EXIT_SUCCESS 0x10      /* QEMU exit status 33 */
#define QEMU_EXIT_FAILURE 0x11      /* QEMU exit status 35 */

static volatile bool tests_running;

/* ktest_at_end's list for the test running now (the runner's thread
 * only: tests run one at a time). `at_end_open`: inside a test. */
static struct {
    void (*fn)(void *arg);
    void *arg;
} at_end[KTEST_AT_END_MAX];
static size_t at_end_count;
static bool at_end_open;

bool ktest_at_end(void (*fn)(void *arg), void *arg)
{
    if (!at_end_open || at_end_count >= KTEST_AT_END_MAX || fn == NULL)
        return false;
    at_end[at_end_count].fn = fn;
    at_end[at_end_count].arg = arg;
    at_end_count++;
    return true;
}

void ktest_at_end_cancel(void (*fn)(void *arg), void *arg)
{
    for (size_t i = at_end_count; i-- > 0;) {
        if (at_end[i].fn != fn || at_end[i].arg != arg)
            continue;
        for (size_t k = i; k + 1 < at_end_count; k++)
            at_end[k] = at_end[k + 1];
        at_end_count--;
        return;
    }
}

/* Run what was left for the end above entry `base`, the last registered
 * first; each entry is taken off before it runs (one that registers more
 * is fine: it runs too). */
static void run_at_end_from(size_t base)
{
    while (at_end_count > base) {
        at_end_count--;
        at_end[at_end_count].fn(at_end[at_end_count].arg);
    }
}

static void run_at_end(void)
{
    run_at_end_from(0);
    at_end_open = false;
}

void ktest_run_inner_into(void (*body)(struct ktest_context *ctx), struct ktest_context *out)
{
    memset(out, 0, sizeof *out);
    if (!at_end_open) {
        out->failed = true;             /* only inside a test */
        return;
    }
    size_t base = at_end_count;
    body(out);
    run_at_end_from(base);
}

bool ktest_run_inner(void (*body)(struct ktest_context *ctx))
{
    struct ktest_context inner;
    ktest_run_inner_into(body, &inner);
    return inner.failed;
}

void ktest_fail(struct ktest_context *ctx, const char *file, int line,
                const char *format, ...)
{
    ctx->failed = true;

    char message[256];
    va_list args;
    va_start(args, format);
    kvsnprintf(message, sizeof message, format, args);
    va_end(args);

    screen_set_color(COLOR_RED);
    kprintf("\n    CHECK FAILED at %s:%d\n      %s\n", file, line, message);
    screen_set_color(COLOR_GRAY);
}

void ktest_skip(struct ktest_context *ctx, const char *format, ...)
{
    ctx->skipped = true;
    va_list args;
    va_start(args, format);
    kvsnprintf(ctx->skip_reason, sizeof ctx->skip_reason, format, args);
    va_end(args);
}

bool ktest_strings_equal(const char *a, const char *b)
{
    return a != NULL && b != NULL && strcmp(a, b) == 0;
}

/*
 * WHAT A TEST LEAVES BEHIND. A failed KCHECK returns from the test at
 * once - possibly in the middle of a stretch with interrupts off, with
 * the other CPUs paused, acting as another account, with a fault switch
 * armed or a program still running. Left like that, every following test
 * would fail for no reason of its own (or the machine would hang). So
 * after each test (and each benchmark suite, kbench.c) things are put
 * back, and what was found is this test's failure.
 */
static void add_line(char *out, size_t size, size_t *found, const char *format, ...)
    __attribute__((format(printf, 4, 5)));
static void add_line(char *out, size_t size, size_t *found, const char *format, ...)
{
    (*found)++;
    size_t used = strlen(out);
    if (used + 3 >= size)
        return;
    if (used > 0) {
        strlcpy(out + used, "; ", size - used);
        used += 2;
    }
    va_list args;
    va_start(args, format);
    kvsnprintf(out + used, size - used, format, args);
    va_end(args);
}

/* The runner's thread only (tests and benchmarks run one at a time). */
#define PIDS_PER_LOOK 32
#define LEFT_PROGRAMS_MAX 32
#define LOOK_THREADS_MAX 256
static struct process_entry proc_look[PIDS_PER_LOOK];
static struct kernel_thread_info thread_look[LOOK_THREADS_MAX];

static int64_t newest_pid(void)
{
    /* process_list gives pids above `after`, not sorted: the largest of
     * each look is where the next starts, so the last look's largest is
     * the newest of all. */
    int64_t after = 0;
    for (;;) {
        size_t n = process_list(proc_look, PIDS_PER_LOOK, after);
        int64_t most = after;
        for (size_t i = 0; i < n; i++)
            if (proc_look[i].pid > most)
                most = proc_look[i].pid;
        if (n == 0 || most == after)
            return after;
        after = most;
    }
}

/* Programs started after `max_pid` that still run: their pids into
 * pids[max] (names into names[size]); how many there are. */
static size_t programs_after(int64_t max_pid, int64_t *pids, size_t max, char *names,
                             size_t size)
{
    size_t count = 0;
    if (size > 0)
        names[0] = '\0';
    /* The account service is the one program meant to outlive a test:
     * the kernel starts it again on demand (accounts_service_start) and
     * every later test that logs in needs it, so a test that brought it
     * back left the system as it should be. Killing it would fail every
     * account test after (found by the first broad run). */
    int64_t service_pid = -1;
    struct process *service = accounts_service_process();
    if (service != NULL) {
        service_pid = service->pid;
        process_put(service);
    }
    for (int64_t after = max_pid;;) {
        size_t n = process_list(proc_look, PIDS_PER_LOOK, after);
        int64_t most = after;
        for (size_t i = 0; i < n; i++) {
            if (proc_look[i].pid > most)
                most = proc_look[i].pid;
            if (proc_look[i].state != PROCESS_ENTRY_RUNNING ||
                proc_look[i].pid == service_pid)
                continue;
            if (count < max)
                pids[count] = proc_look[i].pid;
            size_t used = strlen(names);
            if (used + 2 < size)
                ksnprintf(names + used, size - used, "%s%s (%ld)", used ? ", " : "",
                          proc_look[i].name, proc_look[i].pid);
            count++;
        }
        if (n == 0 || most == after)
            return count;
        after = most;
    }
}

static uint64_t newest_kernel_thread(void)
{
    size_t n = thread_kernel_snapshot(thread_look, LOOK_THREADS_MAX, NULL);
    uint64_t most = 0;
    for (size_t i = 0; i < n; i++)
        if (thread_look[i].id > most)
            most = thread_look[i].id;
    return most;
}

void ktest_leftovers_before(struct ktest_leftovers *before)
{
    before->max_pid = newest_pid();
    before->max_thread_id = newest_kernel_thread();
    security_store_test_get(&before->store_fs, before->store_mount, before->store_folder);
    apps_test_get(&before->apps_fs, before->apps_dir);
}

/*
 * K1311: a test that attaches the security store (or the place for apps)
 * to a folder of its own and fails before it puts the old one back left
 * the store there; the next test of its kind unmounted that folder at its
 * start, and the store's next use read freed memory (a kernel crash in
 * mutex_lock that ended the whole run).
 *
 * What counts: a store or place for apps that moved during the test onto
 * a file system the test owns - one mounted only under /tmp (every test's
 * scratch, which must be left clean anyway), or not mounted at all any
 * more. A move elsewhere is the system's own (homes moving to the
 * encrypted /vault, a system disk chosen again) and is left alone. What
 * counts is put back as it was before the test, if that file system is
 * still mounted (else detached) - the place for apps first, since
 * attaching the store reads the apps' list (apps_load_store) - and the
 * test fails, naming it.
 */
static bool fs_mounted(const struct filesystem *fs, bool *outside_tmp)
{
    static char path[FILE_PATH_MAX];
    struct filesystem *at;
    bool mounted = false;
    *outside_tmp = false;
    for (size_t n = 0; vfs_mount_at_index(n, path, &at); n++) {
        if (at != fs)
            continue;
        mounted = true;
        if (strcmp(path, "/tmp") != 0 && strncmp(path, "/tmp/", 5) != 0)
            *outside_tmp = true;
    }
    return mounted;
}

/* Did the test leave this (the store's or the apps' file system, moved
 * since `was`) on a file system of its own? */
static bool left_on_test_fs(const struct filesystem *now, const struct filesystem *was)
{
    if (now == NULL || now == was)
        return false;
    bool outside_tmp;
    return !fs_mounted(now, &outside_tmp) || !outside_tmp;
}

static bool still_mounted(const struct filesystem *fs)
{
    bool outside_tmp;
    return fs != NULL && fs_mounted(fs, &outside_tmp);
}

static void check_store(const struct ktest_leftovers *before, char *what, size_t size,
                        size_t *found)
{
    static char mount[FILE_PATH_MAX], folder[FILE_PATH_MAX], dir[FILE_PATH_MAX];
    struct filesystem *fs;
    apps_test_get(&fs, dir);
    if (left_on_test_fs(fs, before->apps_fs)) {
        bool back = still_mounted(before->apps_fs);
        add_line(what, size, found, "the place for apps at %s (put back: %s)", dir,
                 back ? before->apps_dir : "none");
        if (back)
            apps_attach(before->apps_fs, before->apps_dir);
        else
            apps_detach();
    }
    security_store_test_get(&fs, mount, folder);
    if (left_on_test_fs(fs, before->store_fs)) {
        bool back = still_mounted(before->store_fs);
        add_line(what, size, found, "the security store at %s/%s (put back: %s%s%s)", mount,
                 folder, back ? before->store_mount : "none", back ? "/" : "",
                 back ? before->store_folder : "");
        if (back)
            security_store_attach(before->store_fs, before->store_mount,
                                  before->store_folder);
        else
            security_store_detach();
    }
}

/* How long programs a test started may take to end after it returned
 * (a kill delivered just before the return, an exit still unwinding),
 * and how long the runner waits for those it kills itself. */
#define PROGRAMS_GRACE_MS 5000
#define PROGRAMS_KILL_MS  3000

static void check_programs(const struct ktest_leftovers *before, char *what, size_t size,
                           size_t *found)
{
    int64_t pids[LEFT_PROGRAMS_MAX];
    char names[160];
    uint64_t deadline = timer_uptime_ms() + PROGRAMS_GRACE_MS;
    size_t left;
    while ((left = programs_after(before->max_pid, pids, LEFT_PROGRAMS_MAX, names,
                                  sizeof names)) > 0 && timer_uptime_ms() < deadline)
        thread_sleep_ms(50);
    if (left == 0)
        return;
    add_line(what, size, found, "%zu program(s) it started still ran %u s after it ended, "
             "killed: %s", left, PROGRAMS_GRACE_MS / 1000, names);
    for (size_t i = 0; i < left && i < LEFT_PROGRAMS_MAX; i++) {
        struct process *p = process_find(pids[i]);
        if (p == NULL)
            continue;                   /* ended meanwhile */
        process_kill(p);
        process_put(p);
    }
    deadline = timer_uptime_ms() + PROGRAMS_KILL_MS;
    while ((left = programs_after(before->max_pid, pids, LEFT_PROGRAMS_MAX, names,
                                  sizeof names)) > 0 && timer_uptime_ms() < deadline)
        thread_sleep_ms(50);
    if (left > 0)
        add_line(what, size, found, "%zu of them would not end when killed: %s", left, names);
}

static void note_kernel_threads(const struct ktest_leftovers *before, char *note, size_t size)
{
    if (size == 0)
        return;
    note[0] = '\0';
    size_t n = thread_kernel_snapshot(thread_look, LOOK_THREADS_MAX, NULL);
    for (size_t i = 0; i < n; i++) {
        if (thread_look[i].id <= before->max_thread_id || thread_look[i].state == THREAD_DEAD)
            continue;
        size_t used = strlen(note);
        if (used + 2 < size)
            ksnprintf(note + used, size - used, "%s%s", used ? ", " : "", thread_look[i].name);
    }
}

size_t ktest_leftovers_check(const struct ktest_leftovers *before, char *what, size_t size,
                             char *note, size_t note_size)
{
    size_t found = 0;
    if (size > 0)
        what[0] = '\0';
    if (smp_others_paused()) {
        smp_resume_others();
        add_line(what, size, &found, "the other CPUs paused");
    }
    if (this_cpu_preempt_count() != 0)
        panic("test left %u spinlock(s) held (preempt_count): later tests can't run",
              this_cpu_preempt_count());
    if (!interrupts_enabled()) {
        interrupts_enable();
        add_line(what, size, &found, "interrupts disabled");
    }
    /* A test that made its thread's ACPICA allocations fail and stopped
     * before switching it off (K653 review). */
    if (acpi_os_test_fail_allocations_left())
        add_line(what, size, &found, "ACPICA's allocations failing");
    /* Tests run as root; one that acts as `user` (perm_test.c) and stops
     * half-way must not make every later test a test of `user`. */
    struct cred now = cred_current();
    if (!cred_is_root(&now)) {
        cred_set_current(CRED_ROOT);
        add_line(what, size, &found, "the thread acting as uid %u", now.uid);
    }
    /* Fault switches and test hooks (ktest_knobs.c), all switched off. */
    char knobs[192];
    size_t armed = ktest_knobs_disarm(knobs, sizeof knobs);
    if (armed > 0)
        add_line(what, size, &found, "%zu test switch(es) on: %s", armed, knobs);
    check_programs(before, what, size, &found);
    check_store(before, what, size, &found);
    note_kernel_threads(before, note, note_size);
    return found;
}

/*
 * /tmp is a ramfs: what a test leaves there stays in RAM for every later
 * test. The net tools' end-to-end test left 12 MiB of downloads there,
 * and with them Notepad's 50 MB save, about 360 tests later, failed
 * (K654). So a test that ends with more file data in /tmp than it began
 * with, or more names in /tmp itself, fails, naming what is there. (Both:
 * a helper that truncates and refills its output file hides a new file's
 * bytes, and a folder left behind has none.)
 */
static uint64_t tmp_used_bytes(void)
{
    struct fs_info info;
    if (vfs_statfs("/tmp", &info) < 0 || info.total_bytes < info.free_bytes)
        return 0;
    return info.total_bytes - info.free_bytes;
}

/* How many names /tmp itself holds (not below): for the "mem:" line. */
static size_t tmp_names(void)
{
    struct vfs_file *dir;
    if (vfs_open("/tmp", FILE_READ | FILE_DIRECTORY, &dir) < 0)
        return 0;
    size_t count = 0;
    struct file_entry entry;
    while (vfs_readdir(dir, &entry) == 1 && count < 100000)
        count++;
    vfs_close(dir);
    return count;
}

static void check_tmp_left_clean(struct ktest_context *ctx, uint64_t before,
                                 size_t names_before)
{
    uint64_t after = tmp_used_bytes();
    size_t names_after = tmp_names();
    if (after <= before && names_after <= names_before)
        return;
    char names[160] = "";
    size_t used = 0;
    struct vfs_file *dir;
    if (vfs_open("/tmp", FILE_READ | FILE_DIRECTORY, &dir) == 0) {
        struct file_entry entry;
        while (vfs_readdir(dir, &entry) == 1 && used + 4 < sizeof names) {
            int n = ksnprintf(names + used, sizeof names - used, "%s%s", used ? " " : "",
                              entry.name);
            if (n < 0 || (size_t)n >= sizeof names - used) {
                strlcpy(names + used, used ? " ..." : "...", sizeof names - used);
                break;
            }
            used += (size_t)n;
        }
        vfs_close(dir);
    }
    ktest_fail(ctx, __FILE__, __LINE__,
               "the test left %lu KiB and %zu name(s) in /tmp (RAM, for every later test): %s",
               after > before ? (after - before) / 1024 : 0,
               names_after > names_before ? names_after - names_before : 0, names);
}

/*
 * Boot options for chasing a rare failure: "ktest=WORD" runs only the
 * tests whose name contains WORD ("ktest=a,b": a or b), and
 * "ktest.repeat=N" (1-1000) runs them
 * N times over (make test-one KTEST=WORD REPEAT=N). Each pass counts.
 * "ktest.dirs=src/drivers/,src/net/" runs only the tests whose source
 * file starts with one of those (comma-separated) paths: `make test-iommu`
 * runs the tests of the code that reaches devices this way.
 * "ktest.not=WORD" (or "a,b") leaves out the tests whose name contains
 * WORD, even if ktest= names them, and the run says how many it left
 * out: the usual test images carry "ktest.not=csharp" because the C#
 * test programs are on an image of their own (`make test-csharp`,
 * docs/CSHARP.md section 6).
 * "ktest.until=WORD" stops after the first test (in the run's order)
 * whose name contains WORD: the run up to one test, in the order of the
 * full run, for a failure that only comes after the tests before it.
 * "ktest.mem=1" prints, after each test, where the memory is (one line,
 * the format at print_memory_line below): for memory a test leaves behind.
 */
bool ktest_option_value(const char *cmdline, const char *key, char *out, size_t size)
{
    return ktest_option(cmdline, key, out, size) == KTEST_OPTION_FOUND;
}

enum ktest_option_result ktest_option(const char *cmdline, const char *key, char *out,
                                      size_t size)
{
    size_t key_len = strlen(key);
    if (size > 0)
        out[0] = '\0';
    for (const char *p = cmdline; *p != '\0';) {
        while (*p == ' ')
            p++;
        const char *word = p;
        while (*p != '\0' && *p != ' ')
            p++;
        size_t len = (size_t)(p - word);
        if (len > key_len && strncmp(word, key, key_len) == 0 && word[key_len] == '=') {
            size_t n = len - key_len - 1;
            if (n == 0)
                return KTEST_OPTION_EMPTY;
            if (n >= size)
                return KTEST_OPTION_TOO_LONG;
            memcpy(out, word + key_len + 1, n);
            out[n] = '\0';
            return KTEST_OPTION_FOUND;
        }
    }
    return KTEST_OPTION_ABSENT;
}

/*
 * USB sticks are found a little after boot, one after another, and each
 * one that arrives automounts every disk nobody has mounted yet - a test's
 * RAM disk too, in the middle of the test. So wait until the disks stop
 * changing (no new one for 300 ms; at most 3 s) before the first test.
 */
static size_t count_disks(void)
{
    /* block_get_all takes a reference on each: give them back at once,
     * or every disk there at boot gains about 150 that are never
     * dropped, and unplugging one (block_unregister waits for its
     * references) hangs the test that tries (audit 13). */
    struct block_device *devices[64];
    size_t n = block_get_all(devices, 64);
    block_put_all(devices, n);
    return n;
}

void ktest_wait_for_disks(void)
{
    size_t seen = count_disks();
    uint64_t quiet = 0;
    for (uint64_t waited = 0; quiet < 300 && waited < 3000; waited += 20) {
        thread_sleep_ms(20);
        size_t now = count_disks();
        quiet = now == seen ? quiet + 20 : 0;
        seen = now;
    }
}

/* Is `file` under one of the comma-separated paths in `dirs` ("" = all)? */
static bool in_dirs(const char *file, const char *dirs)
{
    if (dirs[0] == '\0')
        return true;
    for (const char *p = dirs; *p != '\0';) {
        const char *end = strchr(p, ',');
        size_t n = end != NULL ? (size_t)(end - p) : strlen(p);
        if (n > 0 && strncmp(file, p, n) == 0)
            return true;
        p += n + (end != NULL);
    }
    return false;
}

/* Does `name` contain one of the comma-separated words of `only`? ("":
 * every name does.) */
bool ktest_name_matches(const char *name, const char *only)
{
    if (only[0] == '\0')
        return true;
    for (const char *p = only; *p != '\0';) {
        const char *end = strchr(p, ',');
        size_t n = end != NULL ? (size_t)(end - p) : strlen(p);
        for (const char *h = name; n > 0 && *h != '\0'; h++)
            if (strncmp(h, p, n) == 0)
                return true;
        p += n + (end != NULL);
    }
    return false;
}

bool ktest_selected(const struct ktest *test, const struct ktest_selection *sel)
{
    if (!sel->selfcheck && strncmp(test->name, KTEST_SELFCHECK_PREFIX,
                                   sizeof KTEST_SELFCHECK_PREFIX - 1) == 0)
        return false;                   /* the runner's own checks: asked for only */
    return ktest_name_matches(test->name, sel->only) && in_dirs(test->file, sel->dirs) &&
           (sel->left_out[0] == '\0' || !ktest_name_matches(test->name, sel->left_out));
}

size_t ktest_count_selected(const struct ktest *const *tests, size_t n,
                            const struct ktest_selection *sel, size_t *excluded)
{
    size_t count = 0, out = 0;
    for (size_t i = 0; i < n; i++) {
        const struct ktest *t = tests[i];
        if (sel->left_out[0] != '\0' && ktest_name_matches(t->name, sel->only) &&
            in_dirs(t->file, sel->dirs) && ktest_name_matches(t->name, sel->left_out))
            out++;
        if (!ktest_selected(t, sel))
            continue;
        count++;
        if (sel->until[0] != '\0' && ktest_name_matches(t->name, sel->until))
            break;
    }
    if (excluded != NULL)
        *excluded = out;
    return count;
}

bool ktest_parse_number(const char *text, uint64_t min, uint64_t max, uint64_t *out)
{
    uint64_t n = 0;
    if (text[0] == '\0')
        return false;
    for (const char *c = text; *c != '\0'; c++) {
        if (*c < '0' || *c > '9')
            return false;
        uint64_t digit = (uint64_t)(*c - '0');
        if (n > (UINT64_MAX - digit) / 10)
            return false;
        n = n * 10 + digit;
    }
    if (n < min || n > max)
        return false;
    *out = n;
    return true;
}

/* ------------------------------------------------------------ watchdog -- */

/* Written by the runner (the piece's fields first, `started_ms` last with
 * release; 0 between pieces), read by the watchdog thread. */
static struct {
    struct thread *thread;              /* the watchdog                    */
    struct thread *runner;
    const char *kind, *name, *file;
    uint64_t budget_ms;
    uint64_t started_ms;                /* atomic; 0: nothing watched      */
    int quit;                           /* atomic                          */
    bool fired;
} watch;

#define WATCH_LOOK_MS 250
#define WATCH_WAITS_MAX 64
static struct thread_wait_info watch_waits[WATCH_WAITS_MAX];

/* The runner's call chain, read from its stack where context_switch left
 * it: rflags, rbp, rbx, r12-r15 pushed, rsp saved (context_switch.asm),
 * so rbp is the 6th word. Only while it is off every CPU; the reads are
 * fault-safe (it may wake meanwhile: then the trace is cut short). */
static void print_runner(struct thread *t)
{
    size_t n = thread_wait_snapshot(watch_waits, WATCH_WAITS_MAX);
    const char *waits_on = NULL;
    for (size_t i = 0; i < n && i < WATCH_WAITS_MAX; i++)
        if (watch_waits[i].id == t->id)
            waits_on = watch_waits[i].wait;
    enum thread_state state = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    bool on_cpu = __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE);
    kprintf("  The runner (thread %lu '%s') is %s%s%s%s.\n", t->id, t->name,
            thread_state_name(state), waits_on != NULL ? ", waiting on '" : "",
            waits_on != NULL ? (waits_on[0] ? waits_on : "(a queue with no name)") : "",
            waits_on != NULL ? "'" : "");
    if (state == THREAD_RUNNING || on_cpu) {
        kprintf("  It runs on a CPU (a loop that never ends, or a very long one): its "
                "stack can't be read while it runs.\n");
        return;
    }
    uint64_t rbp;
    if (probe_read_u64((const void *)(t->saved_rsp + 5 * sizeof(uint64_t)), &rbp) != 0) {
        kprintf("  Its saved stack can't be read.\n");
        return;
    }
    stacktrace_print(rbp);
}

static void print_blocked(void)
{
    size_t n = thread_wait_snapshot(watch_waits, WATCH_WAITS_MAX);
    kprintf("  Blocked threads (%zu%s): id name - what it waits on\n", n,
            n > WATCH_WAITS_MAX ? ", the first shown" : "");
    for (size_t i = 0; i < n && i < WATCH_WAITS_MAX; i++) {
        const struct thread_wait_info *w = &watch_waits[i];
        kprintf("    %lu %s - %s%s%s\n", w->id, w->name, w->wait[0] ? w->wait : "(no name)",
                w->has_deadline ? ", with a deadline" : "",
                w->idle ? ", idle (waits for work)" : "");
    }
}

static void watch_fire(uint64_t ran_ms)
{
    watch.fired = true;
    screen_set_color(COLOR_RED);
    kprintf("\n\nktest: HUNG - the %s %s (%s) did not end within %lu s (it ran %lu s; "
            "budget: ktest.timeout / kbench.timeout).\n",
            watch.kind, watch.name, watch.file, watch.budget_ms / 1000, ran_ms / 1000);
    screen_set_color(COLOR_GRAY);
    print_runner(watch.runner);
    print_blocked();
    screen_set_color(COLOR_RED);
    kprintf("\nktest: a hung %s can't be stopped safely (it may hold locks); the run ends "
            "here. %s %s HUNG. SOME TESTS FAILED\n", watch.kind, watch.kind, watch.name);
    screen_set_color(COLOR_GRAY);
    ktest_exit_qemu(false);
    /* Not in QEMU (nothing at the port): the machine stays as it is, for
     * a look; the watchdog has said what it knows. */
}

static int watchdog_thread(void *argument)
{
    (void)argument;
    while (!__atomic_load_n(&watch.quit, __ATOMIC_ACQUIRE)) {
        thread_sleep_ms(WATCH_LOOK_MS);
        if (watch.fired)
            continue;
        uint64_t started = __atomic_load_n(&watch.started_ms, __ATOMIC_ACQUIRE);
        if (started == 0 || watch.budget_ms == 0)
            continue;
        uint64_t now = timer_uptime_ms();
        if (now - started <= watch.budget_ms)
            continue;
        /* Still the same piece? (It may have ended just now.) */
        if (__atomic_load_n(&watch.started_ms, __ATOMIC_ACQUIRE) != started)
            continue;
        watch_fire(now - started);
    }
    return 0;
}

bool ktest_watch_start(void)
{
    watch.runner = thread_current();
    __atomic_store_n(&watch.started_ms, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&watch.quit, 0, __ATOMIC_RELEASE);
    watch.fired = false;
    watch.thread = thread_create("ktest watchdog", watchdog_thread, NULL);
    return watch.thread != NULL;
}

void ktest_watch_begin(const char *kind, const char *name, const char *file, uint64_t budget_ms)
{
    __atomic_store_n(&watch.started_ms, 0, __ATOMIC_RELEASE);
    watch.kind = kind;
    watch.name = name;
    watch.file = file;
    watch.budget_ms = budget_ms;
    uint64_t now = timer_uptime_ms();
    __atomic_store_n(&watch.started_ms, now != 0 ? now : 1, __ATOMIC_RELEASE);
}

void ktest_watch_end(void)
{
    __atomic_store_n(&watch.started_ms, 0, __ATOMIC_RELEASE);
}

void ktest_watch_stop(void)
{
    ktest_watch_end();
    if (watch.thread == NULL)
        return;
    __atomic_store_n(&watch.quit, 1, __ATOMIC_RELEASE);
    thread_join(watch.thread);
    watch.thread = NULL;
}

/*
 * "ktest.mem=1": one line after each test, every figure in KiB:
 *
 *     mem: free=F cache=C clean=L blocks=B heap=H tmp=T promised=P procs=N names=M
 *
 * free      the page allocator's free pages (deferred frees included);
 * cache     the page cache (file pages), clean= of those, droppable;
 * blocks    the disk block cache (4 KiB blocks);
 * heap      the kernel heap's slab and large-block pages;
 * tmp       what the files in /tmp hold (a ramfs: RAM);
 * promised  memory promised to programs and not yet given RAM;
 * procs     programs alive (a number, not KiB);
 * names     names in /tmp itself (a number: files and folders left there).
 *
 * The difference between two lines is what the test between them kept.
 * tools/ktest_mem.py sums a log's lines into the tests that keep the most.
 */
static void print_memory_line(void)
{
    struct pmm_stats pmm;
    pmm_get_stats(&pmm);
    struct kheap_stats heap;
    kheap_get_stats(&heap);
    struct block_cache_stats blocks;
    block_cache_stats(&blocks);
    struct fs_info tmp;
    uint64_t tmp_bytes = 0;
    if (vfs_statfs("/tmp", &tmp) == 0 && tmp.total_bytes >= tmp.free_bytes)
        tmp_bytes = tmp.total_bytes - tmp.free_bytes;
    kprintf("    mem: free=%lu cache=%lu clean=%lu blocks=%lu heap=%lu tmp=%lu "
            "promised=%lu procs=%zu names=%zu\n",
            pmm.free_pages * 4, (uint64_t)page_cache_pages() * 4,
            (uint64_t)page_cache_clean_pages() * 4, blocks.blocks * 4,
            (heap.slab_pages + heap.large_pages + heap.registry_pages) * 4,
            tmp_bytes / 1024, user_memory_promised_pages() * 4, process_count(), tmp_names());
}

/* Stop the run before any test: `why` (a boot option that can't be
 * honoured, or a choice that picks nothing) - never a different run than
 * asked, and never a green one that ran nothing. */
static bool refuse_run(const char *format, ...) __attribute__((format(printf, 1, 2)));
static bool refuse_run(const char *format, ...)
{
    char why[256];
    va_list args;
    va_start(args, format);
    kvsnprintf(why, sizeof why, format, args);
    va_end(args);
    screen_set_color(COLOR_RED);
    kprintf("\nktest: %s\n", why);
    kprintf("\n0 of 1 tests passed. SOME TESTS FAILED\n");
    screen_set_color(COLOR_GRAY);
    ktest_exit_qemu(false);
    return false;
}

/* A number option: absent (the default), or digits in min..max; false
 * (and the run refused) for anything else. */
static bool number_option(const char *cmdline, const char *key, uint64_t min, uint64_t max,
                          uint64_t *value)
{
    char text[16];
    enum ktest_option_result r = ktest_option(cmdline, key, text, sizeof text);
    if (r == KTEST_OPTION_ABSENT)
        return true;
    if (r == KTEST_OPTION_FOUND && ktest_parse_number(text, min, max, value))
        return true;
    return refuse_run("the boot option %s= is %s: it takes a whole number from %lu to %lu. "
                      "No tests run, rather than a different run than asked.", key,
                      r == KTEST_OPTION_EMPTY ? "empty" : r == KTEST_OPTION_TOO_LONG ?
                      "too long" : "not such a number", min, max);
}

/* The names of the skipped tests, for the summary. */
#define SKIPPED_NAMES 384

bool ktest_run_all(void)
{
    /* The linker symbols are separate objects to C: compute the count from
     * their addresses as integers, not by subtracting the pointers. */
    size_t all = (size_t)((uintptr_t)__kernel_tests_end - (uintptr_t)__kernel_tests_start) /
                 sizeof(__kernel_tests_start[0]);
    const char *cmdline = boot_info()->cmdline;
    static struct ktest_selection sel;
    memset(&sel, 0, sizeof sel);
    /* K400/K740: a choice of tests that doesn't fit its buffer (or is
     * empty) must stop the run - never quietly become the full run. */
    const struct { const char *key; char *out; size_t size; } picks[] = {
        { "ktest", sel.only, sizeof sel.only }, { "ktest.dirs", sel.dirs, sizeof sel.dirs },
        { "ktest.not", sel.left_out, sizeof sel.left_out },
        { "ktest.until", sel.until, sizeof sel.until },
    };
    for (size_t k = 0; k < sizeof picks / sizeof picks[0]; k++) {
        enum ktest_option_result r = ktest_option(cmdline, picks[k].key, picks[k].out,
                                                  picks[k].size);
        if (r == KTEST_OPTION_TOO_LONG || r == KTEST_OPTION_EMPTY)
            return refuse_run("the boot option %s= is %s (at most %zu characters): no tests "
                              "run, rather than a different set than asked. Split the list.",
                              picks[k].key, r == KTEST_OPTION_EMPTY ? "empty" : "too long",
                              picks[k].size - 1);
    }
    /* Numbers and switches too (audit 13): a soak asked as ktest.repeat=
     * that isn't a number must not quietly run once. */
    uint64_t repeat = 1, show_memory = 0, timeout_s = KTEST_TIMEOUT_DEFAULT_S;
    uint64_t no_skip = 0, selfcheck = 0;
    if (!number_option(cmdline, "ktest.repeat", 1, 1000, &repeat) ||
        !number_option(cmdline, "ktest.mem", 0, 1, &show_memory) ||
        !number_option(cmdline, "ktest.timeout", 0, 86400, &timeout_s) ||
        !number_option(cmdline, "ktest.no_skip", 0, 1, &no_skip) ||
        !number_option(cmdline, "ktest.selfcheck", 0, 1, &selfcheck))
        return false;
    sel.selfcheck = selfcheck != 0;

    size_t excluded = 0;
    size_t count = ktest_count_selected(__kernel_tests_start, all, &sel, &excluded);
    /* A choice that picks nothing (a typo in `make test-one KTEST=`) is
     * no pass: the bench runner refuses it too (audit 13). */
    if (count == 0)
        return refuse_run("no test matches the choice (ktest=%s ktest.dirs=%s ktest.not=%s "
                          "ktest.until=%s): nothing to run is no pass. Check the name.",
                          sel.only, sel.dirs, sel.left_out, sel.until);
    size_t total = count * (size_t)repeat;
    size_t passed = 0, skipped = 0;
    static char skipped_names[SKIPPED_NAMES];
    skipped_names[0] = '\0';

    ktest_wait_for_disks();
    tests_running = true;
    if (sel.dirs[0] != '\0')
        kprintf("Running %zu kernel tests (those in %s)...\n", total, sel.dirs);
    else if (sel.only[0] != '\0' || repeat > 1)
        kprintf("Running %zu kernel tests (those with '%s' in their name, %lu time%s)...\n",
                total, sel.only, repeat, repeat == 1 ? "" : "s");
    else
        kprintf("Running %zu kernel tests...\n", total);
    if (excluded > 0)
        kprintf("  (%zu left out by ktest.not=%s: they run on an image of their own)\n",
                excluded, sel.left_out);
    if (sel.until[0] != '\0')
        kprintf("  (stopping after the first test with '%s' in its name)\n", sel.until);
    if (timeout_s != KTEST_TIMEOUT_DEFAULT_S)
        kprintf("  (each test may take %lu s%s: ktest.timeout)\n", timeout_s,
                timeout_s == 0 ? " - no limit" : "");
    if (show_memory)
        print_memory_line();
    if (!ktest_watch_start())
        kprintf("ktest: no watchdog thread (out of memory): a hung test is seen only by the "
                "host's time limit\n");

    size_t run_number = 0;
    for (uint64_t round = 0; round < repeat; round++)
    for (size_t i = 0, in_round = 0; i < all && in_round < count; i++) {
        const struct ktest *test = __kernel_tests_start[i];
        if (!ktest_selected(test, &sel))
            continue;
        in_round++;
        struct ktest_context ctx = { .failed = false };

        kprintf("  [%2zu/%zu] %-45s ", ++run_number, total, test->name);
        uint64_t tmp_before = tmp_used_bytes();
        size_t names_before = tmp_names();
        struct ktest_leftovers before;
        ktest_leftovers_before(&before);
        uint64_t start = timer_ticks();
        at_end_count = 0;
        at_end_open = true;
        ktest_watch_begin("test", test->name, test->file, timeout_s * 1000);
        test->function(&ctx);
        run_at_end();
        ktest_watch_end();
        uint64_t elapsed_ms = timer_ticks_to_ms(timer_ticks() - start);
        char left[320], note[160];
        if (ktest_leftovers_check(&before, left, sizeof left, note, sizeof note) > 0)
            ktest_fail(&ctx, __FILE__, __LINE__, "the test left: %s", left);
        check_tmp_left_clean(&ctx, tmp_before, names_before);

        if (ctx.failed) {
            screen_set_color(COLOR_RED);
            kprintf("    FAIL (%s)\n", test->file);
        } else if (ctx.skipped) {
            screen_set_color(no_skip ? COLOR_RED : COLOR_YELLOW);
            kprintf("SKIP (%s)%s\n", ctx.skip_reason,
                    no_skip ? ": a failure here (ktest.no_skip=1)" : "");
            skipped++;
            passed += !no_skip;
            size_t used = strlen(skipped_names);
            if (used + 2 < sizeof skipped_names)
                ksnprintf(skipped_names + used, sizeof skipped_names - used, "%s%s",
                          used ? ", " : "", test->name);
        } else {
            screen_set_color(COLOR_GREEN);
            kprintf("ok");
            screen_set_color(COLOR_GRAY);
            kprintf(" (%lu ms)\n", elapsed_ms);
            passed++;
        }
        screen_set_color(COLOR_GRAY);
        if (note[0] != '\0')
            kprintf("    note: kernel threads it started still run: %s\n", note);
        if (show_memory)
            print_memory_line();
    }
    ktest_watch_stop();

    /* Shut the disks down properly, like `shutdown` does: the host checks
     * the volumes afterwards. A volume still in use here means a test
     * leaked an open file - that is a failure too. */
    int busy = storage_shutdown();
    if (busy > 0) {
        screen_set_color(COLOR_RED);
        kprintf("\n%d volume(s) could not be unmounted: a test left files open\n", busy);
        total++;
    }

    /* After everything ran (programs, files, crashes, out-of-memory
     * tests), the allocators' own data must still be consistent: a damaged
     * bitmap or free list that no single test noticed fails the run. */
    char problem[192];
    if (!pmm_check_consistency(problem, sizeof problem)) {
        screen_set_color(COLOR_RED);
        kprintf("\nPage allocator inconsistent after the tests: %s\n", problem);
        total++;
    } else if (!kheap_check_consistency(problem, sizeof problem)) {
        screen_set_color(COLOR_RED);
        kprintf("\nKernel heap inconsistent after the tests: %s\n", problem);
        total++;
    } else {
        kprintf("\nPage allocator and kernel heap: consistent after all tests\n");
    }

    if (skipped > 0) {
        screen_set_color(no_skip ? COLOR_RED : COLOR_YELLOW);
        kprintf("\n%zu test(s) skipped (could not run here%s): %s\n", skipped,
                no_skip ? "; failures with ktest.no_skip=1" : "", skipped_names);
    }
    bool all_passed = passed == total;
    screen_set_color(all_passed ? COLOR_GREEN : COLOR_RED);
    kprintf("\n%zu of %zu tests passed%s. %s\n", passed, total,
            skipped > 0 && !no_skip ? " (skipped ones among them)" : "",
            all_passed ? "ALL TESTS PASSED" : "SOME TESTS FAILED");
    screen_set_color(COLOR_GRAY);

    tests_running = false;
    ktest_exit_qemu(all_passed);
    return all_passed;
}

void ktest_mark_running(bool running)
{
    tests_running = running;
}

bool ktest_is_running(void)
{
    return tests_running;
}

void ktest_exit_qemu(bool success)
{
    outb(QEMU_EXIT_PORT, success ? QEMU_EXIT_SUCCESS : QEMU_EXIT_FAILURE);
}

void ktest_report_panic(void)
{
    if (tests_running)
        outb(QEMU_EXIT_PORT, QEMU_EXIT_FAILURE);
}
