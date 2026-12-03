/*
 * config_folder.h - /config, the one folder where programs keep settings.
 *
 * Every program finds its settings in the same place, /config (see
 * user/include/settings.h for the file format and the library). What is
 * BEHIND that folder depends on the computer:
 *
 *   with a FAT32 disk    /config shows /disk/LearnOS/Config (a bind mount,
 *                        vfs_bind): settings survive a restart, and Windows
 *                        or Linux can read them from the disk too.
 *   without one          /config is a small RAM filesystem: everything
 *                        works the same, but is forgotten at shutdown.
 *
 * The folder MOVES when disks come and go, and takes the settings along:
 *   - `mount` of a disk (or `format` and then `mount`): the settings made
 *     in RAM so far are copied to the disk - those the disk doesn't have
 *     yet - and /config shows the disk from then on.
 *   - `umount` of that disk: its settings are copied into a new RAM
 *     /config first, so programs keep working, and only then is the disk
 *     released.
 * Programs notice nothing but the path staying valid. Only a settings file
 * held open at the very moment of a move can stop it (-EBUSY); the library
 * keeps files open for microseconds, so in practice it doesn't happen.
 */
#ifndef FS_CONFIG_FOLDER_H
#define FS_CONFIG_FOLDER_H

#include <stdbool.h>
#include <stddef.h>

struct filesystem;

#define CONFIG_PATH        "/config"
#define CONFIG_DISK_FOLDER "LearnOS/Config"     /* on the disk: /disk/LearnOS/Config */

/* Set up /config (after the disks were mounted at boot). */
void config_folder_init(void);

/* A disk was mounted: move /config onto it, if it isn't on one already. */
void config_folder_attach(void);

/* `fs` is about to be unmounted: if /config is on it, move it into RAM.
 * 0, or an error (then the unmount must not go ahead). */
int  config_folder_detach(struct filesystem *fs);

/* Where /config really is: "/disk/LearnOS/Config", or "" when in RAM.
 * Returns whether it is kept on a disk. */
bool config_folder_where(char *out, size_t size);

#endif
