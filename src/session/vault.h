/*
 * vault.h - the homes and settings, encrypted (PLAN.md S8).
 *
 * WHAT IT IS
 * The ENCRYPTED HOMES VOLUME: a partition root chose (`homes setup
 * PARTITION`), holding an encrypted volume (block/crypt.h: AES-256-XTS
 * under password key slots) with ext4 inside, laid out like the FAT32
 * system disk was:
 *     Kovalen/Home/NAME    the homes (private: fs->private_dir)
 *     Kovalen/System       the security store: accounts, policy, log
 *     Kovalen/Logs         the kernel's log
 * Opened, it is mounted at /vault, and /home and /config show its homes
 * (session/homes.h). Someone with the stick in another computer sees the
 * header and random bytes: not the files, not their names, not the
 * accounts.
 *
 * UNLOCKING: THE LOGIN DOES IT
 * The accounts file is inside, so before the volume is open there are no
 * accounts to check a password against. So the first login of a boot
 * goes to the volume first: the name finds its key slot, the password
 * unwraps the volume key (account_check_password calls
 * vault_before_password_check). Right: the volume opens, the accounts
 * are read from it, and the login goes on as always. Wrong: refused, the
 * same answer as a wrong password, with a growing wait after the third.
 * The console (and the rescue console) log in the same way: root's
 * password opens the volume there. While it is locked, homes are in
 * memory and nobody can log in any other way - root's built-in password
 * in memory opens nothing.
 *
 * Every account gets its slot the first time it logs in while the
 * volume is open (`homes setup` makes root's; the others are made when
 * they next log in, so after a restart someone who has logged in since
 * opens it). Changing a password (passwd, the forced change, root
 * setting one) re-wraps that account's slot; deleting an account removes
 * it; creating one adds it.
 *
 * The RECOVERY KEY (shown once by `homes setup` and `homes recovery-key`)
 * opens it when root's password is forgotten: log in as root with the
 * recovery key as the password; root's password becomes that key (change
 * it with passwd).
 *
 * The recovery key stays root's password until root chooses another:
 * vault_root_password_is_recovery_key says so (the console's login, the
 * shell and the login screen remind root at every login until then).
 *
 * THE KEY IN MEMORY: LOCKED AT LOGOUT
 * Open, the volume's key schedule is in the kernel's memory
 * (block/crypt.c). When the session ends (homes_session_end), the volume
 * is LOCKED (vault_lock): /home and /config go into memory, the security
 * store and the kernel's log are written and detached (as at shutdown:
 * events wait in memory until the next login), the ext4 inside is synced
 * and unmounted, the volume closed - its key schedules overwritten, its
 * cached sectors zeroed - so the next login needs a password again. If a
 * program still has a file open there, it stays open (logged) and is
 * locked at the next logout. At power-off storage_shutdown wipes the key
 * after the last write. `homes release` locks it too, and forgets where
 * it is until the next login (its disk may be repartitioned meanwhile).
 * What is not wiped: memory the ext4 driver freed at the unmount (heap
 * blocks are not cleared), and the account service's table (names and
 * salted hashes, as at boot).
 *
 * WHAT IS NOT ENCRYPTED
 * The volume's header (salts, wrapped keys, iterations; a salted hash per
 * slot that lets someone confirm a GUESSED account name), its size, and
 * the boot stick's FAT32 volume: the boot files, and a small note
 * (Kovalen/ENCRYPTED, the volume's id) saying where the homes went.
 *
 * THE FAT32 SYSTEM DISK AND THE RAM HOMES STAY for computers without an
 * encrypted volume. After `homes setup`, the FAT32 disk's Kovalen/Home,
 * System and Logs are overwritten with zeros and deleted (flash memory
 * may keep old copies of sectors, out of anyone's reach but a lab's).
 */
#ifndef SESSION_VAULT_H
#define SESSION_VAULT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VAULT_PATH          "/vault"
#define VAULT_DEVICE        "crypt0"
#define VAULT_FAT_NOTE      "Kovalen/ENCRYPTED"     /* on the old FAT32 disk */

/* Look for an encrypted homes volume on the disks (boot, and before a
 * login while none is known). True if one is there (open or not). */
bool vault_scan(void);
/* Is there one (found, set up), and is it open? */
bool vault_present(void);
bool vault_is_open(void);
/*
 * FAIL CLOSED (K1186): encrypted homes known on this computer even when
 * their disk is missing or can't be read. vault_noted_on: the FAT32 system
 * disk at `mount` carries VAULT_FAT_NOTE (its homes moved into a volume) -
 * readable or not. vault_noted_missing: a mounted system disk (/diskN)
 * carries one while no volume is present. vault_known: present, or noted
 * missing - the rescue console's empty-password root reset is refused then
 * (session.c), as a missing volume must never look like none.
 */
bool vault_noted_on(const char *mount);
bool vault_noted_missing(void);
bool vault_known(void);
/* Open and set up (READY): what homes.c puts /home on. */
bool vault_ready_open(void);
/* homes.c: /home is on the volume now (wipes what a move left behind). */
void vault_homes_switched(void);

/*
 * The login's first step (proc/accounts.c): with a locked volume, try to
 * open it with name and password. 0: nothing to open, or opened.
 * -EACCES: no; -EAGAIN: wait (vault_wait_ms) first.
 */
int  vault_before_password_check(const char *name, const char *password);
/* How long `name` must wait before its next try (0: now). Per name since
 * G8 (vault.c, THE WAIT AFTER WRONG PASSWORDS): one name's wrong
 * passwords make nobody else wait. */
uint64_t vault_wait_ms(const char *name);
/* The volume is open and the accounts are locked (proc/accounts.h,
 * FAIL CLOSED): is `password` the recovery key? 0, -EACCES (counted as a
 * wrong password for root), -EAGAIN (root must wait first), -ENOENT
 * (not open). */
int  vault_recovery_key_check(const char *password);
/* After a right password: the account's slot, if it has none yet. */
void vault_password_known(const char *name, const char *password);
/* After a password change, or a new account: its slot re-wrapped (or
 * made). 0 or why not (then the volume doesn't know the new password:
 * logged). */
int  vault_password_changed(const char *name, const char *password);
/* After an account is deleted: its slot goes. (account_delete refuses
 * while the volume is locked: the accounts file is inside, so the delete
 * could not be kept there either; G8.) */
void vault_account_deleted(const char *name);

/*
 * Should homes.c use the FAT32 volume at `mount` as the system disk? It
 * reads the note an earlier setup left there: false when the homes moved
 * to an encrypted volume. Also finishes what an interrupted setup left:
 * a note for a volume never finished is taken back (the FAT32 disk is
 * used as before); the old folders of a finished one are wiped.
 */
bool vault_fat_usable(const char *mount);

/*
 * `homes setup`: make the encrypted volume on `device` (a partition; with
 * `allow_whole` a whole disk, for the tests), move the homes, the
 * security store and the logs into it, and switch to it. `root_password`
 * must be root's. A recovery key is made and written to `recovery_out`
 * (CRYPT_RECOVERY_TEXT bytes). `progress` (may be NULL) hears what
 * happens, a line at a time. `iterations`: 0 for the normal count.
 * 0, or an error: -EEXIST (there is one already), -EPERM (not a disk it
 * may use: the NVMe SSD, the boot partitions), -EACCES (not root's
 * password), -EBUSY (mounted, in use), -EROFS, -ENOSPC (too small for
 * what there is to move).
 */
typedef void (*vault_progress)(const char *line, void *arg);
int  vault_setup(const char *device, const char *root_password, bool allow_whole,
                 uint32_t iterations, char *recovery_out, vault_progress progress, void *arg);
/* A new recovery key (the old one stops working). Volume open. */
int  vault_new_recovery_key(char *recovery_out);

struct vault_status {
    bool     present, open, ready;
    char     device[16];                /* "sata1p2"                    */
    uint64_t data_bytes;
    uint32_t slots_used;
    bool     recovery;
    bool     hardware;                  /* AES-NI                       */
    uint32_t iterations;
    uint32_t failures;                  /* wrong passwords since the last right one */
};
void vault_get_status(struct vault_status *out);
/* Locked, and `name` has no slot in its header (K157: an account that
 * existed before `homes setup` and hasn't been given one). */
bool vault_locked_without_key(const char *name);
/* Has `name` a key slot? (Open volume only.) */
bool vault_has_slot(const char *name);

/*
 * Lock the volume (see THE KEY IN MEMORY): /home into memory, /vault
 * unmounted, the volume closed and its keys wiped. `forget`: and don't
 * look for it again until vault_look_again (homes release). 0 (also when
 * it wasn't open), or -EBUSY: files are open there; it stays open and
 * /home stays on it.
 */
int  vault_lock(bool forget);
void vault_look_again(void);

/* Is root's password the recovery key (a login used it, and root has not
 * chosen a new one since)? Known once root has logged in this boot. */
bool vault_root_password_is_recovery_key(void);

/* At power-off (storage_shutdown), after everything is written. */
void vault_shutdown(void);

/* For tests: close the volume and forget it (homes go back to what was
 * there before). 0 or -EBUSY. */
int  vault_test_forget(void);
/* For tests that make encrypted volumes of their own (block/crypt_test.c):
 * while on, vault_scan finds nothing, so no mount in the test makes the
 * vault take the test's volume as the homes (which would change what the
 * logins of the tests after it do). Since K495 the vault keeps no
 * reference to a disk it found, so this is no longer what lets the
 * test's disk go. Kernel tests only (KASSERTed). */
void vault_test_ignore_volumes(bool on);
/* For tests: vault_setup on a whole disk, with the fewest iterations,
 * moving the FAT32 system disk mounted at `fat` (NULL: /home, as if it
 * were in memory), wherever the homes are now. */
int  vault_test_setup(const char *device, const char *root_password, const char *fat,
                      char *recovery_out, vault_progress progress, void *arg);

#endif
