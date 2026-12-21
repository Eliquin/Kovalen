/*
 * session/homes_sys.h - the DISK_HOMES_* calls (abi/disk.h, G8d stage 4):
 * the kernel shell's `homes` as system calls, for the program homes.
 * DISK_HOMES_SETUP is keepfiles_setup_partition (session/keepfiles.h).
 */
#ifndef SESSION_HOMES_SYS_H
#define SESSION_HOMES_SYS_H

#include <stdint.h>
#include "proc/cred.h"
#include "abi/disk.h"

/* Kernel copies in and out: proc/syscall_disk.c copies once, and wipes
 * the request after. Each returns 0 or the call's error (abi/disk.h). */
int homes_sys_status(const struct cred *who, struct disk_homes_status *out);
/* `out` is cleared, then holds the new key (the caller wipes it). The
 * syscall writes its user copy once before calling (see abi/disk.h). */
int homes_sys_recovery(const struct cred *who, struct disk_homes_request *req,
                       struct disk_homes_key *out);
int homes_sys_release(const struct cred *who, struct disk_homes_busy *out);
int homes_sys_attach(const struct cred *who, struct disk_homes_request *req);

#endif
