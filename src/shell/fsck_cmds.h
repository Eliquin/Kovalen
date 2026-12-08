/*
 * fsck_cmds.h - the exFAT half of `fsck` (the FAT32 half is in files.c).
 */
#ifndef SHELL_FSCK_CMDS_H
#define SHELL_FSCK_CMDS_H

#include <stdbool.h>

/* `fsck WHERE [repair]` when WHERE is an exFAT volume (a folder it is
 * mounted at, or its device, mounted or not) or any device: does it all
 * and returns true. False: WHERE is a folder, and not exFAT's - the FAT32
 * code goes on with it. */
bool fsck_exfat(const char *where, bool repair);

#endif
