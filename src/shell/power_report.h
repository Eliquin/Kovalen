/*
 * power_report.h - `power report [seconds] [file]` (power_report.c):
 * records the power kit's figures for a while into a file and prints a
 * summary (docs/POWER.md).
 */
#ifndef SHELL_POWER_REPORT_H
#define SHELL_POWER_REPORT_H

/* `args`: what follows "power report" on the command line. */
void power_report(const char *args);

#endif
