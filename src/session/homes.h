/*
 * homes.h - /home, the private folders of the accounts, and /config.
 *
 * Every account has a home folder, /home/NAME, where its files and its
 * settings are kept. Only its owner and root can see it: for anyone
 * else it is not there at all - not in the listing of /home, and not when
 * asked for by name. The KERNEL enforces that, in the file system itself
 * (fs/fat.c, fs/ramfs.c; on ext4 the VFS, fs->private_dir), so no
 * program, path trick or spelling can get around it while Kovalen is
 * running.
 *
 * WHERE /home IS
 *   encrypted homes     /home shows /vault/Kovalen/Home: ext4 inside the
 *                       encrypted volume `homes setup` made (vault.h),
 *                       once a login opened it. Until then /home is in
 *                       RAM, and no FAT32 disk is used for homes.
 *   with a FAT32 disk   /home shows /disk/Kovalen/Home (a bind mount).
 *                       The disk is a SYSTEM disk from then on: the FAT
 *                       driver gives every file an owner by where it is
 *                       (fs/fat.c, "ownership"), and the accounts are kept
 *                       in Kovalen/System, which only root can read.
 *   without one         /home is in RAM, with the same rules (ramfs's
 *                       private folders) - but forgotten at shutdown.
 * The choice is made at boot, and again before each login (a disk
 * plugged in meanwhile is used from then on; homes in RAM are lost then).
 *
 * SETTING UP A DISK (once)
 * The first time a FAT32 disk becomes the system disk, Kovalen/System,
 * Kovalen/Home and Kovalen/Home/root are made, and the files that were
 * loose on the disk are MOVED into root's home - from then on only root
 * sees them. (Not on a disk Kovalen boots from: its boot files must stay
 * where the firmware looks for them. Then nothing is moved.) The old
 * shared settings folder, Kovalen/Config, becomes root's settings.
 *
 * /config
 * Programs keep their settings in /config (fs/config.h has the format).
 * While someone is logged in, it shows THEIR /home/NAME/Settings: each
 * account has its own settings. Between sessions there is no /config.
 */
#ifndef SESSION_HOMES_H
#define SESSION_HOMES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct filesystem;

#define HOME_PATH          "/home"
#define CONFIG_PATH        "/config"
#define HOME_SETTINGS      "Settings"           /* in each home          */
#define HOMES_DISK_FOLDER  "Kovalen/Home"       /* on the system disk    */
#define SYSTEM_DISK_FOLDER "Kovalen/System"

/* At boot, after the disks are mounted: choose where /home is (setting a
 * disk up the first time) and read the accounts from it. */
void homes_init(void);

/* Before a login: a disk that came since is used now (see the top). */
void homes_refresh(void);

/* A disk was mounted / is about to be unmounted. detach: 0, or -EBUSY
 * when /home is on it and someone is logged in. */
void homes_attach(void);
int  homes_detach(struct filesystem *fs);

/* Make /home/NAME for a new account (root does). 0 or an error. */
int  homes_create(const char *name, uint32_t uid);
/* The account is gone: delete its home, or keep it for root as
 * "NAME.old" (".old2", ...). Writes the new name to `kept_as`. */
int  homes_retire(const char *name, bool delete_files, char *kept_as, size_t size);

/* Someone logs in: make sure their home exists, show its Settings as
 * /config. The home's path goes to `home_out` (FILE_PATH_MAX). */
int  homes_session_begin(const char *name, uint32_t uid, char *home_out);
/* They logged out: no /config any more; encrypted homes are locked
 * (vault_lock) and a `homes release` ends. */
void homes_session_end(void);

/* Where the homes are: "/disk/Kovalen/Home", or "" in RAM. Returns
 * whether they are kept on a disk. */
bool homes_where(char *out, size_t size);

/* In this session /config is not the person's Settings (their home or
 * Settings folder could not be made or shown): it is an empty read-only
 * folder, so settings are refused rather than saved elsewhere, and
 * LOGIN_INFO says LOGIN_FLAG_NO_SETTINGS for the desktop to tell them. */
bool homes_config_missing(void);

/* The programs with a file open on `fs` (or started from a file there),
 * as "notepad (12), files (14)" into `out` (cut to `size`); how many.
 * `homes release` and the logout name them; one pass over every process. */
size_t homes_holders(struct filesystem *fs, char *out, size_t size);

/* Delete a folder and everything in it (as the caller). 0 or the first
 * error. */
int  homes_delete_tree(const char *path);

/*
 * `homes release` (root, during a session): /home and /config leave the
 * disk they are on (a FAT32 system disk, or the encrypted homes, which
 * are locked and forgotten - vault_lock) for memory, so that disk can be
 * unmounted and repartitioned. Everything is written first (the
 * accounts, the security store, the logs). Until the session ends (or
 * homes_reattach) they stay in memory: what is saved in /home meanwhile
 * is in memory only. The next login picks the disk again.
 * 0; -ENOENT (they are in memory already); -EBUSY: programs have files
 * open there - named in `busy` ("notepad (12), files (14)"; may be empty
 * when it is the kernel's own).
 */
int  homes_release(char *busy, size_t size);
bool homes_released(void);
/* `homes attach`: back onto the disk during the session. A FAT32 disk at
 * once; encrypted homes only become findable again (root's password then
 * opens them, as at a login). 0, -EALREADY (not released), -ENOENT (no
 * disk for them now), -EBUSY. */
int  homes_reattach(void);
/* vault.c: /home and /config into memory now (session or not). */
int  homes_to_memory(void);

/* `homes setup` is done: /home and /config move onto the encrypted homes
 * (session/vault.h) now, even during a session. 0, or -EBUSY when files
 * are open where /home is (it moves at the next login then). */
int  homes_use_vault_now(void);
/* Keep files with /home in memory (K822): the accounts and the security
 * store onto the new volume at /vault before it is marked ready, so a
 * restart before /home can move keeps them. 0 (also when /home is on a
 * disk, whose system folder was copied), or why not: the setup stops. */
int  homes_keep_accounts_on_vault(void);
/* The setup was undone: the accounts back in memory (before /vault is
 * unmounted). */
void homes_accounts_off_vault(void);
/* For tests: /home leaves the encrypted homes again. */
void homes_leave_vault(void);
/* For tests: choose where /home goes as between sessions (the test
 * runner's console session doesn't hold it where it is). */
void homes_test_choose(void);

/* For tests (K1022): only the disk mounted at `mount` may hold /home
 * (NULL: any, as normally). */
void homes_test_only_disk(const char *mount);
/* For tests (K992): a one-shot hook homes_retire calls as it starts to
 * delete a home it has moved out of the way (homes_lock not held). */
void homes_test_retire_hook(void (*hook)(void));
/* Off again, for the test runner (src/test/ktest_knobs.c); true if it was on. */
bool homes_test_retire_hook_disarm(void);

#endif
