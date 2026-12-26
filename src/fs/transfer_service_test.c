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
