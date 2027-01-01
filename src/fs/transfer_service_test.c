/*
 * transfer_service_test.c - transferk, the person's transfer service
 * (TR2; docs/TRANSFERS.md section 11), on the real kernel:
 *
 *   - `transferk --selftest`: the whole service in one process (a job
 *     made, a conflict decided by message, the copy checked, an agent and
 *     another account refused, the job forgotten with its journal);
 *   - a transferk of one account and real clients in other processes:
 *     its own account's copy goes through it, and a program of another
 *     account is refused by the kernel's record of who sent the message
 *     (SYS_PORT_RECEIVE_WHO), not by anything the program says; a second
 *     transferk on the same journals stops at once (the folder's lock).
 *
 * The rules themselves are proven on the host (transfer-service-host-
 * test, with fake ports) and fuzzed (fuzz-transfer-service).
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "drivers/timer.h"
#include "input/input.h"
#include "proc/port.h"
#include "lib/kprintf.h"
#include "lib/errno.h"
#include "sched/thread.h"
#include "lib/string.h"

static int run_as(const char *const *argv, int argc, struct cred who, uint64_t ms)
{
    struct process *p = NULL;
    int err = process_spawn_as(argv[0], argv, argc, NULL, "/", 0, &who, &p);
    if (err != 0 || p == NULL)
        return err != 0 ? err : -1;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(ms)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
        code = -1;
    }
    process_release(p);
    return code;
}

KTEST(transferk_selftest_passes)
{
    const char *argv[] = { "transferk", "--selftest" };
    KCHECK_EQ(run_as(argv, 2, CRED_USER, 120000), 0);
}

KTEST(transferk_serves_its_own_account_only)
{
    const char *argv[] = { "transferk", "--test-port", "transferk-ktest",
                           "--config", "/tmp/transferk-ktest" };
    struct cred user = CRED_USER;
    struct process *service = NULL;
    KCHECK_EQ(process_spawn_as("transferk", argv, 5, NULL, "/", 0, &user, &service), 0);
    if (service == NULL)
        return;
    const char *same[] = { "transfertest", "service", "transferk-ktest", "same" };
    KCHECK_EQ(run_as(same, 4, CRED_USER, 120000), 0);
    const char *other[] = { "transfertest", "service", "transferk-ktest", "other" };
    KCHECK_EQ(run_as(other, 4, CRED_ROOT, 60000), 0);
    /* A second transferk on the same journals would resume the same
     * jobs: it finds the folder locked and stops (3). */
    const char *second[] = { "transferk", "--test-port", "transferk-ktest2",
                             "--config", "/tmp/transferk-ktest" };
    KCHECK_EQ(run_as(second, 5, CRED_USER, 60000), 3);
    /* transferk runs until stopped (the desktop stops it at log out). */
    process_kill(service);
    int code;
    process_wait(service, &code, false, WAIT_FOREVER);
    process_release(service);
    /* The job was forgotten, so its journal is gone: only the instance
     * lock is left (vfs_rmdir refuses a folder that isn't empty), and
     * /tmp is left as found. */
    KCHECK_EQ(vfs_unlink("/tmp/transferk-ktest/.lock"), 0);
    KCHECK_EQ(vfs_rmdir("/tmp/transferk-ktest"), 0);
}

/* K1540: `transfer sums` with a checksum it can't list as a b2sum line
 * (an empty path) says so and exits 1, never a shorter list that looks
 * whole (K1440's L14). transferk never sends such a record, so
 * transfertest runs the command against a stand-in service that does. */
KTEST(transfer_sums_says_a_checksum_it_left_out)
{
    const char *argv[] = { "transfertest", "sums-left-out" };
    KCHECK_EQ(run_as(argv, 2, CRED_USER, 60000), 0);
}

/* The transferk processes alive now, and all of them (ended ones not yet
 * collected too). */
static void count_transferk(int *alive, int *all)
{
    static struct process_info info[128];
    size_t n = process_snapshot(info, 128);
    *alive = *all = 0;
    for (size_t i = 0; i < n && i < 128; i++) {
        if (strcmp(info[i].name, "transferk") != 0)
            continue;
        (*all)++;
        if (info[i].state == PROCESS_ALIVE)
            (*alive)++;
    }
}

/* A desktop killed (a crash, a test) has no time to stop its transferk.
 * transferk watches the desktop's port and ends when it hangs up; it
 * used to ping every 2 s, so it lived on for up to 2 s - a stray process
 * and its memory in whatever ran next (the full test's process and page
 * counts caught it). Killed right after transferk came up, the old ping
 * was 2 s away: the 500 ms limit fails it every time. */
KTEST(the_desktops_transferk_ends_with_the_desktop_and_pins_no_file)
{
    int alive, all;
    count_transferk(&alive, &all);
    KCHECK_EQ(all, 0);                      /* none left by earlier tests */
    static const char *const argv[] = { "desktop" };
    struct process *desktop = NULL;
    input_reset_state();
    KCHECK_EQ(process_spawn_flags("desktop", argv, 1, NULL, "/", SPAWN_FOREGROUND, &desktop), 0);
    if (desktop == NULL)
        return;
    /* transferk has told the desktop its port: it is watching. */
    bool up = false;
    for (int i = 0; i < 400 && !up; i++) {
        struct port *port = port_lookup("desktop");
        if (port != NULL)
            kobject_put(&port->object);
        count_transferk(&alive, &all);
        up = port != NULL && alive == 1;
        if (!up)
            thread_sleep_ms(25);
    }
    KCHECK(up);
    thread_sleep_ms(100);                   /* past tell_desktop, into its wait */

    /* It holds nothing open in its journal folder: an open file there
     * pinned /config, so Keep files couldn't move it onto the encrypted
     * volume (K822). The disks refuse to delete an open file (-EBUSY):
     * the lock file it used to hold for life is either not there or can
     * go. */
    int gone = vfs_unlink("/config/transfers/.lock");
    KCHECK(gone == 0 || gone == -ENOENT);
    /* Still one per person: a second one of the same account stops (3). */
    const char *second[] = { "transferk" };
    KCHECK_EQ(run_as(second, 1, CRED_ROOT, 20000), 3);

    process_kill(desktop);
    int code = -1;
    KCHECK_EQ(process_wait(desktop, &code, false, timer_deadline_ms(5000)), 0);
    uint64_t gone_at = timer_uptime_ms();
    uint64_t took = 0;
    do {
        count_transferk(&alive, &all);
        took = timer_uptime_ms() - gone_at;
        if (alive != 0)
            thread_sleep_ms(10);
    } while (alive != 0 && took < 5000);
    kprintf("    transferk ended %lu ms after the desktop\n", (unsigned long)took);
    KCHECK_EQ(alive, 0);
    KCHECK(took < 500);
    /* And nothing of it is left to collect. */
    for (int i = 0; i < 200 && all != 0; i++) {
        thread_sleep_ms(10);
        count_transferk(&alive, &all);
    }
    KCHECK_EQ(all, 0);
    process_set_foreground(0);
    process_release(desktop);
    input_reset_state();
}
