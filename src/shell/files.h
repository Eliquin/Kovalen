/* files.h - shell commands for files, directories and disks. See files.c. */
#ifndef SHELL_FILES_H
#define SHELL_FILES_H

void cmd_pwd(const char *args);
void cmd_cd(const char *args);
void cmd_ls(const char *args);
void cmd_cat(const char *args);
void cmd_echo(const char *args);
void cmd_touch(const char *args);
void cmd_cp(const char *args);
void cmd_mv(const char *args);
void cmd_ln(const char *args);
void cmd_readlink(const char *args);
void cmd_rm(const char *args);
void cmd_mkdir(const char *args);
void cmd_rmdir(const char *args);
void cmd_df(const char *args);
void cmd_sync(const char *args);
void cmd_disks(const char *args);
void cmd_lspci(const char *args);
void cmd_mount(const char *args);
void cmd_umount(const char *args);
void cmd_eject(const char *args);
void cmd_format(const char *args);
void cmd_fsck(const char *args);
void cmd_shutdown(const char *args);
void cmd_reboot(const char *args);

#endif
