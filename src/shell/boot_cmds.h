/*
 * boot_cmds.h - the shell's `bootcheck`: the boot files' hashes, as the
 * boot judged them and checked again now (boot/verified_boot.h). For the
 * rescue console above all (PLAN.md Boot hardening item 8).
 */
#ifndef SHELL_BOOT_CMDS_H
#define SHELL_BOOT_CMDS_H

void cmd_bootcheck(const char *args);

#endif
