/*
 * transfer_engine_test.c - the transfer engine (user/transfer) on the
 * kernel's real file systems: the program transfertest copies, moves and
 * deletes trees inside the RAM file system and between it and the test
 * disk (FAT32), with verify read back from the disk (K4), Replace with
 * EXPECT (K2), the confined calls (K3), the reader thread, the journal
 * file and a resume from it (docs/TRANSFERS.md section 8). The engine's
 * rules themselves are proven on the host (make transfer-engine-host-test).
 */
#include "test/ktest.h"
#include "fs/vfs.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "drivers/timer.h"

KTEST(transfer_engine_works_on_ram_and_fat)
{
    const char *argv[] = { "transfertest", "/disk" };
    int argc = vfs_mounted_at("/disk") != NULL ? 2 : 1;
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_as("transfertest", argv, argc, NULL, "/", 0, &root, &p), 0);
    if (p == NULL)
        return;
    int code = -1;
    if (process_wait(p, &code, false, timer_deadline_ms(300000)) != 0) {
        process_kill(p);
        process_wait(p, &code, false, WAIT_FOREVER);
    }
    process_release(p);
    KCHECK_EQ(code, 0);
}
