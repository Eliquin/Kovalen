/*
 * fsck_cmds.h - the exFAT half of `fsck` (the FAT32 half is in files.c).
 */
#ifndef SHELL_FSCK_CMDS_H
#define SHELL_FSCK_CMDS_H

#include <stdbool.h>
#include <stddef.h>

/* `fsck WHERE [repair]` when WHERE is an exFAT volume (a folder it is
 * mounted at, or its device, mounted or not) or any device: does it all
 * and returns true. False: WHERE is a folder, and not exFAT's - the FAT32
 * code goes on with it. */
bool fsck_exfat(const char *where, bool repair);
/* May a repair write `dev` (held)? NULL, or why not (copied into
 * reason[size] where it comes from the device): never the NVMe SSD,
 * through any stacking - whatever the boot options say (audit 13: the
 * FAT32 repair once had only the read-only gate) - and never a read-only
 * device. Every repair path of the console asks this. */
struct block_device;
const char *fsck_refusal(struct block_device *dev, char *reason, size_t size);
/* Should a console repair stop at its next safe step? True once the
 * computer is shutting down (shell/power.h): the stop callback of every
 * console repair (exfat_fsck_device_ex, struct fat_progress's
 * stop_repair). `unused` is the callbacks' context. */
bool fsck_repair_should_stop(void *unused);

/* Tests only: `hook` (NULL: none) is called by a repair after the volume
 * was unmounted, before its device is looked up and claimed again. */
void fsck_test_after_unmount(void (*hook)(const char *name));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool fsck_test_after_unmount_disarm(void);

#endif
