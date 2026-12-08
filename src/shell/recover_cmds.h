/*
 * recover_cmds.h - `recover SOURCE DEST` (root: copy a file or a folder
 * tree onto another disk, checked and resumable) and `du [FOLDER]`.
 */
#ifndef SHELL_RECOVER_CMDS_H
#define SHELL_RECOVER_CMDS_H

void cmd_recover(const char *args);
void cmd_du(const char *args);

#endif
