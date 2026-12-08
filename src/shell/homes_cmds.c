/*
 * homes_cmds.c - `homes`: where the homes are, and encrypting them
 * (session/vault.h). Root only.
 *
 *   homes                     where the homes, the accounts and the
 *                             settings are kept; with encrypted homes,
 *                             the volume and who has a key to it
 *   homes setup PARTITION     make PARTITION an encrypted volume with
 *                             ext4 inside and move everything there
 *   homes recovery-key        a new recovery key (the old one stops
 *                             working)
 *   homes release             /home and /config into memory until the
 *                             next login, so their disk can be changed
 *   homes attach              back onto the disk now
 */
#include "shell/homes_cmds.h"
#include "shell/common.h"
#include "shell/users.h"
#include "session/homes.h"
#include "session/vault.h"
#include "block/crypt.h"
#include "block/block.h"
#include "proc/accounts.h"
#include "proc/cred.h"
#include "lib/sha256.h"                 /* secure_zero */
#include "lib/string.h"
#include "lib/format.h"
#include "lib/errno.h"
#include "lib/kprintf.h"

#define MAX_WORDS 4

static void size_text(uint64_t bytes, char *out, size_t size)
{
    shell_size_text(bytes, out, size);
}

/*
 * The people without a key to the open volume (accounts made before
 * `homes setup` that haven't been given one: K157). With the volume
 * locked at every logout they can't open it themselves; a password set
 * by root makes their key.
 */
static void say_missing_keys(void)
{
    struct account_entry a;
    char names[200];
    size_t used = 0, count = 0;
    names[0] = '\0';
    const char *first = NULL;
    char first_name[ACCOUNT_NAME_MAX];
    for (size_t i = 0; account_at(i, &a); i++) {
        if (a.uid == UID_ROOT || a.uid < ACCOUNT_FIRST_UID || a.uid == UID_NOBODY ||
            vault_has_slot(a.name))
            continue;
        if (first == NULL) {
            strlcpy(first_name, a.name, sizeof first_name);
            first = first_name;
        }
        if (used < sizeof names) {
            int n = ksnprintf(names + used, sizeof names - used, "%s%s", count > 0 ? ", " : "",
                              a.name);
            used += n > 0 ? (size_t)n : 0;
        }
        count++;
    }
    if (count == 0)
        return;
    kprintf("These accounts can't open the encrypted homes yet: %s. Set a new password for "
            "each\nwith 'passwd %s' (they can change it after logging in).\n", names, first);
}

static void status(void)
{
    if (homes_released()) {
        kprintf("The homes are RELEASED ('homes release'): /home and /config are in memory "
                "until\nthe next login; their disk is untouched. 'homes attach' puts them "
                "back now.\n");
        return;
    }
    struct vault_status v;
    vault_get_status(&v);
    char where[FILE_PATH_MAX];
    bool kept = homes_where(where, sizeof where);
    if (v.present && v.open) {
        char size[16];
        size_text(v.data_bytes, size, sizeof size);
        kprintf("The homes, the accounts and the settings are ENCRYPTED, on %s (%s):\n"
                "  /home is %s; the volume is open (mounted at " VAULT_PATH ").\n",
                v.device, size, kept ? where : "(not yet: at the next login)");
        kprintf("  AES-256-XTS%s; passwords through %u rounds of PBKDF2-SHA-256.\n",
                v.hardware ? " (with the processor's AES-NI)" : " (in software)",
                v.iterations);
        kprintf("  Key slots: %u of %d used%s.\n", v.slots_used, CRYPT_SLOTS,
                v.recovery ? ", one of them the recovery key" : "; NO recovery key");
        kprintf("  Who opens it with their password:");
        struct account_entry a;
        for (size_t i = 0; account_at(i, &a); i++) {
            if (a.uid != UID_ROOT && (a.uid < ACCOUNT_FIRST_UID || a.uid == UID_NOBODY))
                continue;
            if (vault_has_slot(a.name))
                kprintf(" %s", a.name);
        }
        kprintf("\n");
        say_missing_keys();
        return;
    }
    if (v.present) {
        kprintf("The homes are ENCRYPTED, on %s, and not open: the next login opens "
                "them.\n", v.device);
        return;
    }
    if (kept)
        kprintf("The homes are on a FAT32 disk, NOT encrypted: /home is %s.\n"
                "Anyone with the disk in another computer can read them. 'homes setup "
                "PARTITION'\nencrypts them ('homes help' says more).\n", where);
    else
        kprintf("The homes and the accounts are in memory only: they are lost at "
                "shutdown.\n'homes setup PARTITION' keeps them on a disk, encrypted "
                "('homes help').\n");
}

static void help(void)
{
    kprintf("homes                    where the homes, accounts and settings are kept\n"
            "homes setup PARTITION    encrypt them: PARTITION becomes an encrypted volume\n"
            "                         (AES-256-XTS) with ext4 inside, and the homes, the\n"
            "                         accounts, the settings and the logs move into it\n"
            "homes recovery-key       make a new recovery key (the old one stops working)\n"
            "homes release            move /home and /config off their disk into memory until\n"
            "                         the next login, so that disk can be unmounted, resized\n"
            "                         or repartitioned (encrypted homes are locked too)\n"
            "homes attach             put them back on the disk now\n"
            "\n"
            "Once encrypted, a login opens the homes and the logout locks them again:\n"
            "every account's password is a key. Accounts made before the setup get theirs\n"
            "when root sets their password ('passwd NAME'; 'homes' lists them). Someone\n"
            "with the disk in another computer sees random bytes. If every password is\n"
            "forgotten, only the recovery key opens it: log in as root with it as the\n"
            "password. Without either, the files are lost for good.\n");
}

static void progress(const char *line, void *arg)
{
    (void)arg;
    kprintf("%s\n", line);
}

static void show_recovery_key(const char *key)
{
    kprintf("\nThe RECOVERY KEY - write it down and keep it somewhere safe, away from "
            "this computer:\n\n    ");
    shell_color(SHELL_WHITE);
    kprintf("%s", key);
    shell_color(SHELL_GRAY);
    kprintf("\n\nIt opens the encrypted homes if every password is forgotten (log in as "
            "root\nwith it as the password). It is shown only now.\n");
}

static bool read_root_password(char *out, size_t size)
{
    kprintf("root's password: ");
    if (!shell_read_secret(out, size) || out[0] == '\0') {
        kprintf("Cancelled; nothing was changed.\n");
        return false;
    }
    return true;
}

static void setup(const char *device)
{
    char name[BLOCK_NAME_MAX];
    strlcpy(name, device, sizeof name);
    struct block_device *dev = block_get(name);
    if (dev == NULL) {
        kprintf("homes: there is no disk or partition '%s' ('disks' lists them)\n", name);
        return;
    }
    char size[16];
    size_text(dev->sectors * SECTOR_SIZE, size, sizeof size);
    const struct block_device *disk = dev->parent != NULL ? dev->parent : dev;
    bool partition = dev->parent != NULL;
    bool nvme = disk->bus == BLOCK_BUS_NVME;
    bool read_only = dev->read_only || disk->read_only;
    char reason[48];
    strlcpy(reason, dev->read_only_reason[0] ? dev->read_only_reason : disk->read_only_reason,
            sizeof reason);
    block_put(dev);
    if (nvme) {
        kprintf("homes: %s is on the computer's own SSD (NVMe), which Kovalen never "
                "changes.\nChoose a partition on a USB stick or another disk.\n", name);
        return;
    }
    if (!partition) {
        kprintf("homes: %s is a whole disk; choose one of its partitions ('disk show %s';\n"
                "'disk create %s SIZE' makes one).\n", name, name, name);
        return;
    }
    if (read_only) {
        kprintf("homes: %s can't be written (%s).\n", name, reason[0] ? reason : "read-only");
        return;
    }
    char where[FILE_PATH_MAX];
    bool on_fat = homes_where(where, sizeof where);
    kprintf("This ERASES EVERYTHING on %s (%s) and makes it an encrypted volume.\n", name,
            size);
    kprintf("Then the homes, the accounts, the settings and the logs move into it (from %s),\n"
            "and the old copies are overwritten and deleted. From then on a login opens "
            "it.\n", on_fat ? where : "memory");
    kprintf("Type the partition's name (%s) to continue, anything else to cancel: ", name);
    char answer[SHELL_LINE_MAX];
    shell_read_line(answer, sizeof answer);
    if (strcmp(answer, name) != 0) {
        kprintf("Cancelled; nothing was changed.\n");
        return;
    }
    char password[ACCOUNT_PASSWORD_MAX + 1];
    if (!read_root_password(password, sizeof password))
        return;
    char key[CRYPT_RECOVERY_TEXT];
    int err = vault_setup(name, password, false, 0, key, progress, NULL);
    secure_zero(password, sizeof password);
    if (err == 0) {
        show_recovery_key(key);
        secure_zero(key, sizeof key);
        say_missing_keys();
        return;
    }
    switch (err) {
    case -EEXIST:
        kprintf("homes: the homes are encrypted already ('homes' shows where).\n");
        break;
    case -EACCES:
        kprintf("homes: that is not root's password; nothing was changed.\n");
        break;
    case -EPERM:
        kprintf("homes: %s holds the boot files Kovalen starts from; choose another "
                "partition.\n", name);
        break;
    case -EBUSY:
        kprintf("homes: %s is in use (mounted?): 'umount' it first, or choose another.\n",
                name);
        break;
    case -ENOSPC:
        kprintf("homes: %s is too small for what there is to move (and the file system's "
                "journal).\n", name);
        break;
    default: {
        char why[120];
        shell_explain(name, err, why, sizeof why);
        kprintf("homes: can't set up %s: %s\n", name, why);
    }
    }
}

static void new_recovery_key(void)
{
    if (!vault_is_open()) {
        kprintf("homes: there are no open encrypted homes to make a recovery key for.\n");
        return;
    }
    kprintf("A new recovery key replaces the old one, which stops working.\n");
    char password[ACCOUNT_PASSWORD_MAX + 1];
    if (!read_root_password(password, sizeof password))
        return;
    int err = account_check_password("root", password, NULL);
    secure_zero(password, sizeof password);
    if (err != 0) {
        kprintf("homes: that is not root's password; nothing was changed.\n");
        return;
    }
    char key[CRYPT_RECOVERY_TEXT];
    err = vault_new_recovery_key(key);
    if (err < 0) {
        kprintf("homes: can't make a new recovery key (%s); the old one still works.\n",
                error_name(err));
        return;
    }
    show_recovery_key(key);
    secure_zero(key, sizeof key);
}

static void release(void)
{
    char where[FILE_PATH_MAX], busy[200];
    if (!homes_where(where, sizeof where)) {
        kprintf("homes: the homes are in memory already; no disk holds them.\n");
        return;
    }
    bool encrypted = vault_is_open();
    int err = homes_release(busy, sizeof busy);
    if (err == -EBUSY) {
        if (busy[0] != '\0')
            kprintf("homes: these programs have files open in the homes: %s.\n"
                    "Close them (or 'kill' them) and try again. Nothing was changed.\n", busy);
        else
            kprintf("homes: the disk holding the homes is still in use. Nothing was "
                    "changed.\n");
        return;
    }
    if (err < 0) {
        kprintf("homes: can't release the homes (%s). Nothing was changed.\n",
                error_name(err));
        return;
    }
    kprintf("Your homes are now in memory; nothing is lost on the disk; they come back at "
            "the\nnext login (or 'homes attach').\n");
    if (encrypted)
        kprintf("The encrypted volume is locked: opening it again needs a password.\n");
    kprintf("The disk (%s) can be unmounted, resized or repartitioned now.\n"
            "Until then, what you save in /home or /config stays in memory only and is "
            "gone\nat the next login.\n", where);
}

static void attach(void)
{
    int err = homes_reattach();
    if (err == -EALREADY) {
        kprintf("homes: the homes were not released ('homes' shows where they are).\n");
        return;
    }
    if (err == -ENOENT) {
        kprintf("homes: the disk with the homes isn't here (mounted?). They stay in memory;\n"
                "the next login looks again.\n");
        return;
    }
    if (err < 0) {
        kprintf("homes: can't put the homes back now (%s); the next login does.\n",
                error_name(err));
        return;
    }
    if (vault_present() && !vault_is_open()) {
        kprintf("The homes are encrypted: root's password opens them.\n");
        char password[ACCOUNT_PASSWORD_MAX + 1];
        if (!read_root_password(password, sizeof password)) {
            kprintf("They open at the next login.\n");
            return;
        }
        err = account_check_password("root", password, NULL);
        secure_zero(password, sizeof password);
        if (err != 0 || !vault_is_open()) {
            kprintf("homes: that didn't open them; they open at the next login.\n");
            return;
        }
    }
    char where[FILE_PATH_MAX];
    if (homes_where(where, sizeof where))
        kprintf("The homes are back: /home is %s.\n", where);
    else
        kprintf("homes: the homes are still in memory; the next login looks again.\n");
}

void shell_recovery_key_reminder(void)
{
    if (!vault_root_password_is_recovery_key())
        return;
    shell_color(SHELL_RED);
    kprintf("root's password is still the RECOVERY KEY (a login used it to open the "
            "homes).\n");
    shell_color(SHELL_GRAY);
    kprintf("Choose a new one now with 'passwd'. Until you do, this reminder comes at every "
            "login.\n\n");
}

void cmd_homes(const char *args)
{
    if (!shell_is_root()) {
        kprintf("homes: only root can see and change where the homes are kept (try 'sudo "
                "homes')\n");
        return;
    }
    char line[SHELL_LINE_MAX];
    const char *words[MAX_WORDS];
    strlcpy(line, args, sizeof line);
    int count = shell_split(line, words, MAX_WORDS);
    if (count < 0) {
        kprintf("homes: too many words, or a missing \"\n");
        return;
    }
    if (count == 0)
        status();
    else if (strcmp(words[0], "help") == 0)
        help();
    else if (strcmp(words[0], "setup") == 0 && count == 2)
        setup(words[1]);
    else if (strcmp(words[0], "recovery-key") == 0 && count == 1)
        new_recovery_key();
    else if (strcmp(words[0], "release") == 0 && count == 1)
        release();
    else if (strcmp(words[0], "attach") == 0 && count == 1)
        attach();
    else
        kprintf("Usage: homes | homes setup PARTITION | homes recovery-key | homes release |\n"
                "       homes attach | homes help\n");
}
