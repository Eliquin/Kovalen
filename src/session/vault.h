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
 * THE KEY IN MEMORY
 * Open, the volume's key schedule is in the kernel's memory (block/crypt.c)
 * until the power goes: storage_shutdown wipes it after the last write.
 * Logging out does not close it (the files stay protected by their
 * owners and the private homes while Kovalen runs).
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
uint64_t vault_wait_ms(void);
/* After a right password: the account's slot, if it has none yet. */
void vault_password_known(const char *name, const char *password);
/* After a password change, or a new account: its slot re-wrapped (or
 * made). 0 or why not (then the volume doesn't know the new password:
 * logged). */
int  vault_password_changed(const char *name, const char *password);
/* After an account is deleted: its slot goes. */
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
/* Has `name` a key slot? (Open volume only.) */
bool vault_has_slot(const char *name);

/* At power-off (storage_shutdown), after everything is written. */
void vault_shutdown(void);

/* For tests: close the volume and forget it (homes go back to what was
 * there before). 0 or -EBUSY. */
int  vault_test_forget(void);
/* For tests: vault_setup on a whole disk, with the fewest iterations,
 * moving the FAT32 system disk mounted at `fat` (NULL: /home, as if it
 * were in memory), wherever the homes are now. */
int  vault_test_setup(const char *device, const char *root_password, const char *fat,
                      char *recovery_out, vault_progress progress, void *arg);

#endif
