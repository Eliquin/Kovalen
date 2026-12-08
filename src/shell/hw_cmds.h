/*
 * shell/hw_cmds.h - the hardware and the boot, from the System Monitor:
 *
 *   hw [PART]    board (default), drivers, usb, devices, sensors,
 *                watchdog, interrupts, all
 *   boot         Secure Boot and the boot check, the boot policy, the
 *                boot options and how long each boot step took
 *
 * Both run `sysmon --print PART` as the person asking, so the text is the
 * System Monitor's own and its rules apply (serial numbers: root only).
 */
#ifndef SHELL_HW_CMDS_H
#define SHELL_HW_CMDS_H

#include <stdbool.h>

void cmd_hw(const char *args);
void cmd_boot(const char *args);

/* Is `part` one `hw` takes? (The parts sysmon --print knows.) */
bool shell_hw_part_known(const char *part);

#endif
