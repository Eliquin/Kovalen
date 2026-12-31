/* homes_cmds.h - `homes`: where the homes are kept, and encrypting them.
 * See homes_cmds.c. */
#ifndef SHELL_HOMES_CMDS_H
#define SHELL_HOMES_CMDS_H

void cmd_homes(const char *args);

/* If root's password is still the recovery key (session/vault.h): a
 * reminder to change it, for root's login and shell banner. */
void shell_recovery_key_reminder(void);
/* Show a new recovery key: on the screen, never the serial port (audit
 * 13; a test checks it). */
void shell_show_recovery_key(const char *key);

/* Root's console login: one line if this stick can keep the files
 * (session/keepfiles.h) and root hasn't declined. */
void shell_keepfiles_hint(void);

#endif
