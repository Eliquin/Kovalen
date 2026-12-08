/*
 * diag_cmds_test.c - `crashes` and `service log` find the right lines,
 * in a sample log and in this boot's real one.
 */
#include "test/ktest.h"
#include "shell/diag_cmds.h"
#include "proc/cred.h"
#include "mm/kheap.h"
#include "lib/klog.h"
#include "lib/string.h"

static const char sample[] =
    "[   1.000] [ INFO ] initk: netk: starting -> running\n"
    "[   2.000] [ INFO ] netk: DHCP: 10.0.2.15\n"
    "[   3.000] [ WARN ] Program 'desktop' (process 31) crashed: Page fault at draw+0x40\n"
    "[   3.100] [ WARN ] initk: netk: running -> waiting to restart (crashed)\n"
    "[   4.000] [ INFO ] Session: desktop started\n"
    "[   5.000] [ FAIL ] initk: diskk: gave up after 5 restarts -> broken\n"
    "[   6.000] [ INFO ] netkx: not netk\n"
    "*** KERNEL CRASH *** CPU EXCEPTION 14: Page fault\n";

KTEST(shell_crashes_and_service_log_pick_their_lines)
{
    KCHECK_EQ(diag_count_crash_lines(sample), 4u);
    KCHECK_EQ(diag_count_service_lines(sample, "netk"), 3u);   /* not "netkx:" */
    KCHECK_EQ(diag_count_service_lines(sample, "diskk"), 1u);
    KCHECK_EQ(diag_count_service_lines(sample, "nosuch"), 0u);
    KCHECK_EQ(diag_count_crash_lines(""), 0u);

    /* This boot's own log: a crash line put there is found. */
    klog_warn("Program 'ktdiag' (process 99) crashed: a test line");
    char *text = kmalloc(256 * 1024);
    KCHECK(text != NULL);
    if (text != NULL) {
        klog_history_text(text, 256 * 1024);
        KCHECK(diag_count_crash_lines(text) >= 1);
        kfree(text);
    }
    /* The commands themselves (as root, and refused for another). */
    cmd_crashes("");
    cmd_crashes("previous");
    cmd_crashes("nonsense");
    shell_service_log("initk");
    shell_service_log("");
    struct cred before = cred_set_current(CRED_USER);
    cmd_crashes("");
    shell_service_log("netk");
    cred_set_current(before);
}

/* `selftest`: root only; unknown names refused; the chosen apps' own
 * self-tests run and pass. */
KTEST(shell_selftest_runs_the_apps_self_tests)
{
    KCHECK_EQ(diag_selftest("calc search"), 0);
    KCHECK_EQ(diag_selftest("nosuchapp"), -1);
    struct cred before = cred_set_current(CRED_USER);
    KCHECK_EQ(diag_selftest("calc"), -1);
    cred_set_current(before);
}
