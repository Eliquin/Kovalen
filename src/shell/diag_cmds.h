/*
 * diag_cmds.h - finding out what went wrong, from the console (root):
 * `crashes [previous]` and `service log NAME [previous]`, both read from
 * the kernel's log of this boot, or the one kept from the boot before
 * (fs/logkeep.h) - what is left after a crash that restarted the machine.
 */
#ifndef SHELL_DIAG_CMDS_H
#define SHELL_DIAG_CMDS_H

#include <stdbool.h>

void cmd_crashes(const char *args);
/* `service log NAME [previous]` (cmd_service hands it over). */
void shell_service_log(const char *args);

/* For the tests: how many lines of `text` the command would show. */
unsigned diag_count_crash_lines(const char *text);
unsigned diag_count_service_lines(const char *text, const char *name);

/* `selftest [APP...]` (root): each app's own self-test (APP --selftest),
 * one after another, then a line each: passed, FAILED or not installed.
 * Returns how many failed or were missing (for the tests). */
void cmd_selftest(const char *args);
int  diag_selftest(const char *args);

#endif
