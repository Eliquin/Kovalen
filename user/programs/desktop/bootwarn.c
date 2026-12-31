/*
 * bootwarn.c - a release stick that started without a checked signature
 * says so once, as a notification, when the desktop is up (PLAN.md K131).
 *
 * A release stick is meant to run with Secure Boot on: then the firmware
 * and shim checked the boot loader, and Limine and the kernel checked
 * every file. With Secure Boot off (someone at the keyboard can switch it
 * off in the firmware settings), the files are still hash-checked, but a
 * changed boot loader would not be noticed. The kernel log has the same
 * warning ("Verified boot: this release stick ..."); this puts it where
 * the owner sees it. A development stick says nothing: it runs with
 * Secure Boot off by design (only release sticks are signed).
 *
 * Also once per login: root's password is still the recovery key of the
 * encrypted homes (session/vault.h) - change it; and this session's
 * Settings can't be saved (/config is read-only: session/homes.c).
 *
 * And at root's first desktop of a login: "Keep your files on this
 * stick?" (keep_files_offer): `keepfiles --login` asks the kernel whether
 * to offer it (abi/disk.h, DISK_KEEP_ASK) and opens its window only then.
 */
#include "desktop.h"

/* What to say, from how this boot was checked; false: nothing to say. */
static bool boot_warning(const struct hwinfo_system *sy, char *title, size_t title_size,
                         char *body, size_t body_size)
{
    if (sy->boot_policy_built != HWINFO_BOOT_POLICY_RELEASE)
        return false;
    if (sy->boot_policy_verdict == HWINFO_BOOT_VERDICT_DEGRADED) {
        strlcpy(title, "Boot files were left out", title_size);
        snprintf(body, body_size, "%u failed their check (first: %s). Write the stick "
                 "again.", sy->boot_files_left_out,
                 sy->boot_first_problem[0] ? sy->boot_first_problem : "see the log");
        return true;
    }
    if (sy->secure_boot == HWINFO_SECURE_BOOT_ON && sy->shim_validation == 1)
        return false;
    /* A toast shows a title and two short lines. */
    strlcpy(title, sy->secure_boot == HWINFO_SECURE_BOOT_ON ? "Shim's checks not confirmed"
                 : sy->secure_boot == HWINFO_SECURE_BOOT_NOT_UEFI ? "Started without Secure Boot"
                 : sy->secure_boot == HWINFO_SECURE_BOOT_UNKNOWN ? "Secure Boot state unknown"
                 : "Secure Boot is off", title_size);
    strlcpy(body, "A changed boot loader would go unnoticed. Turn Secure Boot on.", body_size);
    return true;
}

void boot_warning_once(void)
{
    static bool done;
    if (done)
        return;
    done = true;
    static struct hwinfo_system sy;     /* ~3.5 KB: not on the stack */
    memset(&sy, 0, sizeof sy);
    if (hwinfo(HWINFO_SYSTEM, &sy, sizeof sy, 0) < 0)
        return;
    char title[WM_NOTIFY_TITLE_MAX], body[WM_NOTIFY_BODY_MAX];
    if (boot_warning(&sy, title, sizeof title, body, sizeof body))
        notify_open(title, body, "info", NOTIFY_OPEN_COMMAND, "settings about");
    /* Root logged in with the encrypted homes' recovery key (it became
     * root's password): at every login until root chooses another. */
    struct login_info login;
    struct account_entry me;
    bool have_login = login_info(&login) == 0;
    if (have_login && (login.flags & LOGIN_FLAG_RECOVERY_KEY) && identity(&me) == 0 &&
        me.uid == 0)
        notify_open("Change root's password", "It is still the recovery key. Settings > Users > "
                    "Change Password, or passwd.", "info", NOTIFY_OPEN_COMMAND, "settings accounts");
    /* The kernel could not show this person's Settings as /config: it is
     * read-only this session (session/homes.c, show_config_locked). */
    if (have_login && (login.flags & LOGIN_FLAG_NO_SETTINGS))
        notify("Settings can't be saved", "Your Settings folder could not be opened, so "
               "changes are not kept this session. See the log.", "info");
}

void keep_files_offer(void)
{
    struct account_entry me;
    if (identity(&me) < 0 || me.uid != 0)
        return;
    /* It asks the kernel, which logs the answer, and opens its window
     * only when there is something to offer; otherwise it just ends. */
    program_launch("keepfiles --login");
}
