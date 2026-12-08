/* homes_cmds.h - `homes`: where the homes are kept, and encrypting them.
 * See homes_cmds.c. */
#ifndef SHELL_HOMES_CMDS_H
#define SHELL_HOMES_CMDS_H

void cmd_homes(const char *args);

/* If root's password is still the recovery key (session/vault.h): a
 * reminder to change it, for root's login and shell banner. */
void shell_recovery_key_reminder(void);

#endif
