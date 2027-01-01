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
#include "proc/syscall_test_fault.h"  /* K1459 */
#include "abi/syscall.h"
#include "abi/file.h"
#include "lib/errno.h"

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

/* K1459: fileops (cp -r, mv across volumes, the Trash's copies) makes a
 * copied folder private in the create itself (SYS_DIR_CREATE with
 * FILE_PRIVATE), never by a chmod after it, which left a moment at the
 * default mode. The fault switch fails transfertest's first
 * FILE_BENEATH_CHMOD: that was the narrowing right after the create (the
 * copy stopped, the folder empty); now it is the folder's own mode at the
 * end, so the file is in and the folder stays 0700. */
KTEST(fileops_makes_a_copied_folder_private_in_its_create)
{
    syscall_test_fault_arm("transfertest", SYS_FILE_BENEATH, FILE_BENEATH_CHMOD, -EIO, 1, 0, 0);
    const char *argv[] = { "transfertest", "fileops-private-folder" };
    struct cred root = CRED_ROOT;
    struct process *p = NULL;
    KCHECK_EQ(process_spawn_as("transfertest", argv, 2, NULL, "/", 0, &root, &p), 0);
    if (p != NULL) {
        int code = -1;
        if (process_wait(p, &code, false, timer_deadline_ms(60000)) != 0) {
            process_kill(p);
            process_wait(p, &code, false, WAIT_FOREVER);
        }
        process_release(p);
        KCHECK_EQ(code, 0);
    }
    KCHECK_EQ(syscall_test_fault_hits(), 1u);
    syscall_test_fault_disarm();
}
