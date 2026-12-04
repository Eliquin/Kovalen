/*
 * syscall_volume.h - SYS_VOLUME (abi/volume.h), implemented in
 * syscall_volume.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_VOLUME_H
#define PROC_SYSCALL_VOLUME_H

#include <stdint.h>
#include "proc/cred.h"

int64_t sys_volume(uint64_t op, uint64_t a, uint64_t b, uint64_t a4, uint64_t a5);

/* What a program running as `who` may eject or mount (the rule is in
 * abi/volume.h; here so the tests check exactly what programs get). */
#define VOLUME_RIGHTS_NONE       0
#define VOLUME_RIGHTS_REMOVABLE  1
#define VOLUME_RIGHTS_ALL        2
int volume_rights(const struct cred *who);

#endif
