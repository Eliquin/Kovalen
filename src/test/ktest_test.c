/*
 * ktest_test.c - the test runner's choice of tests (src/test/ktest.c).
 *
 * The C# test programs (10.7 MB) are on an image of their own
 * (build/kovalen-csharp.iso, `make test-csharp`; owner's decision K652):
 * boot files stay in RAM, and on the 256 MiB test machine they left
 * Notepad's 50 MB self-test short of memory. The usual test images leave
 * the C# tests out with "ktest.not=csharp". These tests hold that word to
 * the tests it must pick: every test of src/proc/csharp_test.c, and no
 * other (the memory_reserved and memory_on_touch tests that C# needed
 * stay in the plain run). And whichever image this is, the C# tests run
 * exactly where their programs are. Their names say "c_sharp", not
 * "csharp", so that word never leaves them out; `make test-csharp` names
 * them too (ktest=csharp,c_sharp).
 *
 * And the runner's own checks (audit 13): a choice that picks nothing
 * is refused, number options are strict, a NULL string fails a check
 * instead of crashing, a skip is told, what a failed test leaves armed
 * or running is put back and named, and waiting for the disks keeps no
 * reference. The watchdog's check (a test that hangs on purpose) and the
 * refused empty choice need runs of their own:
 * tests/ktest-harness-test.sh (make test-harness).
 */
#include "test/ktest.h"
#include "proc/programs.h"
#include "boot/boot_info.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "security/security.h"
#include "security/apps.h"
#include "fs/vfs.h"
#include "proc/cred.h"
#include "proc/port.h"
#include "proc/process.h"
#include "mm/dma.h"
#include "block/block.h"
#include "drivers/timer.h"
#include "sched/wait.h"
#include "sync/spinlock.h"

extern const struct ktest *const __kernel_tests_start[];
extern const struct ktest *const __kernel_tests_end[];

#define CSHARP_FILE "src/proc/csharp_test.c"

KTEST(ktest_not_leaves_out_exactly_the_c_sharp_tests)
{
    size_t all = (size_t)((uintptr_t)__kernel_tests_end - (uintptr_t)__kernel_tests_start) /
                 sizeof(__kernel_tests_start[0]);
    size_t csharp = 0;
    for (size_t i = 0; i < all; i++) {
        const struct ktest *t = __kernel_tests_start[i];
        bool in_file = strcmp(t->file, CSHARP_FILE) == 0;
        bool picked = ktest_name_matches(t->name, "csharp");
        if (in_file != picked)
            ktest_fail(ktest_ctx, __FILE__, __LINE__, "%s (%s): %s by ktest.not=csharp",
                       t->name, t->file, picked ? "wrongly left out" : "not left out");
        csharp += in_file;
    }
    KCHECK(csharp >= 16);
    /* A comma-separated list picks the tests of each of its words. */
    KCHECK(ktest_name_matches("a_csharp_program_runs_on_kovalens_musl", "csharp"));
    KCHECK(ktest_name_matches("memory_reserved_x", "nothing,reserved"));
    KCHECK(!ktest_name_matches("memory_reserved_none_promises_only_what_is_made_usable",
                               "csharp"));
}

KTEST(ktest_c_sharp_tests_run_where_their_programs_are)
{
    const void *image;
    size_t size;
    bool here = program_find("cstests", &image, &size);
    char left_out[64] = "";
    bool has_not = ktest_option_value(boot_info()->cmdline, "ktest.not", left_out,
                                      sizeof left_out);
    bool csharp_left_out = has_not && ktest_name_matches("csharp", left_out);
    /* Programs here: the C# tests must run. Not here: they must be left
     * out by name, never run to fail or skipped in silence. */
    KCHECK_EQ(csharp_left_out, !here);
}

/* K400/K740: an option is found, absent, empty or too long - and the
 * runner stops on the last two instead of running every test. */
KTEST(ktest_options_too_long_or_empty_are_told_apart)
{
    char out[8];
    KCHECK_EQ(ktest_option("a ktest=abc b", "ktest", out, sizeof out), KTEST_OPTION_FOUND);
    KCHECK(strcmp(out, "abc") == 0);
    KCHECK_EQ(ktest_option("ktest.not=x", "ktest", out, sizeof out), KTEST_OPTION_ABSENT);
    KCHECK_EQ(ktest_option("ktest= y", "ktest", out, sizeof out), KTEST_OPTION_EMPTY);
    KCHECK_EQ(ktest_option("ktest=1234567", "ktest", out, sizeof out), KTEST_OPTION_FOUND);
    KCHECK_EQ(ktest_option("ktest=12345678", "ktest", out, sizeof out), KTEST_OPTION_TOO_LONG);
    KCHECK(out[0] == '\0');
    KCHECK(!ktest_option_value("ktest=12345678", "ktest", out, sizeof out));
    KCHECK(ktest_option_value("x ktest.not=csharp", "ktest.not", out, sizeof out) &&
           strcmp(out, "csharp") == 0);
}

/* ---- the runner's own checks (audit 13) ---------------------------------- */

static const struct ktest sample_a = { "alpha_reads_a_file", "src/fs/a_test.c", NULL };
static const struct ktest sample_b = { "beta_reads_a_disk", "src/block/b_test.c", NULL };
static const struct ktest sample_c = { "gamma_csharp_runs", "src/proc/c_test.c", NULL };
static const struct ktest sample_s = { KTEST_SELFCHECK_PREFIX "hangs", "src/test/k_test.c",
                                       NULL };
static const struct ktest *const samples[] = { &sample_a, &sample_b, &sample_c, &sample_s };

/* A choice that matches nothing counts 0 - the runner then refuses the
 * run instead of "0 of 0 tests passed. ALL TESTS PASSED" (make test-one
 * with a mistyped KTEST went green); the runner's own checks are picked
 * only when asked for. */
KTEST(ktest_a_choice_that_matches_nothing_counts_no_test)
{
    struct ktest_selection sel;
    memset(&sel, 0, sizeof sel);
    size_t out = 99;
    KCHECK_EQ(ktest_count_selected(samples, 4, &sel, &out), 3);   /* not the selfcheck */
    KCHECK_EQ(out, 0);
    strlcpy(sel.only, "reads_a_fiel", sizeof sel.only);             /* a typo */
    KCHECK_EQ(ktest_count_selected(samples, 4, &sel, &out), 0);
    strlcpy(sel.only, ",", sizeof sel.only);
    KCHECK_EQ(ktest_count_selected(samples, 4, &sel, &out), 0);
    strlcpy(sel.only, "reads", sizeof sel.only);
    KCHECK_EQ(ktest_count_selected(samples, 4, &sel, &out), 2);
    strlcpy(sel.dirs, "src/fs/", sizeof sel.dirs);
    KCHECK_EQ(ktest_count_selected(samples, 4, &sel, &out), 1);
    memset(&sel, 0, sizeof sel);
    strlcpy(sel.left_out, "csharp", sizeof sel.left_out);
    KCHECK_EQ(ktest_count_selected(samples, 4, &sel, &out), 2);
    KCHECK_EQ(out, 1);
    strlcpy(sel.until, "alpha", sizeof sel.until);
    KCHECK_EQ(ktest_count_selected(samples, 4, &sel, &out), 1);
    memset(&sel, 0, sizeof sel);
    strlcpy(sel.only, "hangs", sizeof sel.only);
    KCHECK_EQ(ktest_count_selected(samples, 4, &sel, &out), 0);    /* not asked for */
    sel.selfcheck = true;
    KCHECK_EQ(ktest_count_selected(samples, 4, &sel, &out), 1);
    KCHECK(!ktest_selected(&sample_s, &(struct ktest_selection){ .selfcheck = false }));
}

/* Number options are taken strictly: a soak asked as ktest.repeat=5x
 * must stop the run, not quietly run once (audit 13). */
KTEST(ktest_number_options_are_strict)
{
    uint64_t v = 7;
    KCHECK(ktest_parse_number("12", 1, 1000, &v) && v == 12);
    KCHECK(ktest_parse_number("0", 0, 1, &v) && v == 0);
    v = 7;
    KCHECK(!ktest_parse_number("", 0, 10, &v));
    KCHECK(!ktest_parse_number("5x", 0, 10, &v));
    KCHECK(!ktest_parse_number("-1", 0, 10, &v));
    KCHECK(!ktest_parse_number("0", 1, 10, &v));
    KCHECK(!ktest_parse_number("1001", 1, 1000, &v));
    KCHECK(!ktest_parse_number("99999999999999999999999", 0, UINT64_MAX, &v));
    KCHECK_EQ(v, 7);                    /* untouched when refused */
}

static void compares_a_null_string(struct ktest_context *ktest_ctx)
{
    const char *none = NULL;
    KCHECK_STR_EQ(none, "text");
}

static void skips_here(struct ktest_context *ktest_ctx)
{
    KSKIP("no %s on this machine", "widget");
}

/* KCHECK_STR_EQ with a NULL fails the check instead of crashing the
 * kernel; KSKIP stops a test and says why. */
KTEST(ktest_null_strings_fail_and_skips_are_told)
{
    struct ktest_context inner;
    ktest_run_inner_into(compares_a_null_string, &inner);
    KCHECK(inner.failed);
    KCHECK(ktest_strings_equal("a", "a"));
    KCHECK(!ktest_strings_equal(NULL, "a") && !ktest_strings_equal("a", NULL) &&
           !ktest_strings_equal(NULL, NULL));
    ktest_run_inner_into(skips_here, &inner);
    KCHECK(!inner.failed);
    KCHECK(inner.skipped);
    KCHECK_STR_EQ(inner.skip_reason, "no widget on this machine");
}

/* A test that arms fault switches and hooks, starts a program and then
 * fails a check before its own clean-up: the runner's after-test check
 * names each thing, switches them off and ends the program. */
static struct process *left_program;
static void no_hook(void) { }
static void dma_hook(enum dma_test_point point, const struct pci_device *dev,
                     dma_addr_t address) { (void)point; (void)dev; (void)address; }

static void leaves_things_armed(struct ktest_context *ktest_ctx)
{
    security_store_test_fail_reads("ktest-knob-file", -EIO, 1000000);
    exec_policy_test_open(true);
    port_test_agent_receive_hook(no_hook);
    dma_set_test_hook(dma_hook);
    const char *argv[] = { "spin", "sleep" };
    KCHECK_EQ(process_spawn("spin", argv, 2, NULL, &left_program), 0);
    KCHECK(false);                      /* the failure before the clean-up */
}

KTEST(ktest_switches_and_programs_left_by_a_failed_test_are_put_back)
{
    struct ktest_leftovers before;
    ktest_leftovers_before(&before);
    left_program = NULL;
    KCHECK(ktest_run_inner(leaves_things_armed));
    char what[512], note[160];
    size_t found = ktest_leftovers_check(&before, what, sizeof what, note, sizeof note);
    kprintf("(found: %s) ", what);
    bool named = strstr(what, "security_store_test_fail_reads") != NULL &&
                 strstr(what, "exec_policy_test_open") != NULL &&
                 strstr(what, "port_test_agent_receive_hook") != NULL &&
                 strstr(what, "dma_set_test_hook") != NULL &&
                 strstr(what, "spin (") != NULL;
    int code = 0;
    bool ended = left_program != NULL && process_wait(left_program, &code, false,
                                                      timer_deadline_ms(5000)) == 0;
    if (left_program != NULL)
        process_release(left_program);
    KCHECK_EQ(found, 2);                /* the switches, the program */
    KCHECK(named);
    KCHECK(ended);
    /* All off now: a second look finds nothing. */
    KCHECK_EQ(ktest_knobs_disarm(what, sizeof what), 0);
    KCHECK_EQ(ktest_leftovers_check(&before, what, sizeof what, note, sizeof note), 0);
}

/* K1311: a test that moves the security store and the place for apps to
 * a folder of its own under /tmp (as the app tests do) and fails before
 * putting them back: the runner's after-test check names both and puts
 * back what was there before, so the folder can go without the store
 * pointing into it (the next app test's unmount of it crashed the run
 * once). A store that is where it was is not touched (the second look). */
#define STORE_TOP "/tmp/ktharness-store"
#define KEEP_TOP  "/ktharness-keep"
static struct filesystem *store_test_fs;

static void leaves_the_store_moved(struct ktest_context *ktest_ctx)
{
    apps_attach(store_test_fs, STORE_TOP "/apps");
    security_store_attach(store_test_fs, STORE_TOP, "Kovalen/System");
    KCHECK(false);                      /* the failure before the clean-up */
}

KTEST(ktest_a_security_store_left_by_a_failed_test_is_put_back)
{
    static char mount[FILE_PATH_MAX], folder[FILE_PATH_MAX], dir[FILE_PATH_MAX];
    store_test_fs = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(store_test_fs != NULL);
    vfs_mkdir(STORE_TOP);
    KCHECK_EQ(vfs_mount(STORE_TOP, store_test_fs), 0);
    vfs_mkdir(STORE_TOP "/Kovalen");
    vfs_mkdir(STORE_TOP "/Kovalen/System");
    vfs_chmod(STORE_TOP "/Kovalen/System", 0700);
    vfs_mkdir(STORE_TOP "/apps");
    struct ktest_leftovers before;
    ktest_leftovers_before(&before);
    struct ktest_context inner;
    ktest_run_inner_into(leaves_the_store_moved, &inner);
    char what[512], note[160];
    size_t found = ktest_leftovers_check(&before, what, sizeof what, note, sizeof note);
    kprintf("(found: %s) ", what);
    struct filesystem *store_fs, *apps_fs;
    security_store_test_get(&store_fs, mount, folder);
    apps_test_get(&apps_fs, dir);
    bool store_back = store_fs == before.store_fs && strcmp(mount, before.store_mount) == 0 &&
                      strcmp(folder, before.store_folder) == 0;
    bool apps_back = apps_fs == before.apps_fs && strcmp(dir, before.apps_dir) == 0;
    /* The folder goes, as the next app test's start removes it. */
    vfs_unlink(STORE_TOP "/Kovalen/System/" SECURITY_STORE_MARKER);
    vfs_unmount(STORE_TOP);
    vfs_rmdir(STORE_TOP);
    KCHECK(inner.failed);
    KCHECK_EQ(found, 2);
    KCHECK(strstr(what, "the security store at " STORE_TOP "/Kovalen/System") != NULL);
    KCHECK(strstr(what, "the place for apps at " STORE_TOP "/apps") != NULL);
    KCHECK(store_back);
    KCHECK(apps_back);
    KCHECK_EQ(ktest_leftovers_check(&before, what, sizeof what, note, sizeof note), 0);

    /* A move onto a file system mounted outside /tmp is the system's own
     * (homes moving to /vault): left where it is, not a leftover. */
    struct filesystem *keep = ramfs_create(UID_ROOT, GID_ROOT, 0755);
    KCHECK(keep != NULL);
    KCHECK_EQ(vfs_mkdir(KEEP_TOP), 0);
    KCHECK_EQ(vfs_mount(KEEP_TOP, keep), 0);
    vfs_mkdir(KEEP_TOP "/Kovalen");
    vfs_mkdir(KEEP_TOP "/Kovalen/System");
    vfs_chmod(KEEP_TOP "/Kovalen/System", 0700);
    ktest_leftovers_before(&before);
    security_store_attach(keep, KEEP_TOP, "Kovalen/System");
    found = ktest_leftovers_check(&before, what, sizeof what, note, sizeof note);
    security_store_test_get(&store_fs, mount, folder);
    bool left_alone = store_fs == keep;
    if (before.store_fs != NULL)
        security_store_attach(before.store_fs, before.store_mount, before.store_folder);
    else
        security_store_detach();
    vfs_unmount(KEEP_TOP);
    vfs_rmdir(KEEP_TOP);
    KCHECK_EQ(found, 0);
    KCHECK(left_alone);
}

/* wait_for_disks used to keep a reference on every disk at each of its
 * up to 150 looks: a disk there at boot could then never be unplugged
 * (block_unregister waits for the references). */
KTEST(ktest_waiting_for_the_disks_keeps_no_reference)
{
    struct block_device *devices[64];
    size_t n = block_get_all(devices, 64);
    uint32_t refs[64];
    for (size_t i = 0; i < n; i++)
        refs[i] = __atomic_load_n(&devices[i]->refs, __ATOMIC_RELAXED);
    ktest_wait_for_disks();
    size_t grew = 0;
    for (size_t i = 0; i < n; i++)
        grew += __atomic_load_n(&devices[i]->refs, __ATOMIC_RELAXED) > refs[i];
    block_put_all(devices, n);
    KCHECK(n > 0);                      /* the test machine has disks */
    KCHECK_EQ(grew, 0);
}

/* Picked only with ktest.selfcheck=1 (tests/ktest-harness-test.sh): it
 * never ends, so the watchdog must name it, show where it waits and end
 * the run as failed. */
static struct spinlock never_lock = SPINLOCK_INIT("ktest selfcheck");
static struct wait_queue never_woken = WAIT_QUEUE_INIT(never_woken, "ktest selfcheck: never woken");

KTEST(ktest_selfcheck_a_hung_test_is_reported)
{
    uint64_t flags = spin_lock_irqsave(&never_lock);
    wait_queue_wait(&never_woken, &never_lock, WAIT_FOREVER);
    spin_unlock_irqrestore(&never_lock, flags);
    KCHECK(false);                      /* never reached: nothing wakes it */
}
