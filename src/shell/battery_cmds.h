/* battery_cmds.h - the shell's `battery` command. See battery_cmds.c. */
#ifndef SHELL_BATTERY_CMDS_H
#define SHELL_BATTERY_CMDS_H

void cmd_battery(const char *args);
/* `battery simulate ARGS` without the root check (the caller made it):
 * the console's command, and the test-build-only serial input of
 * drivers/acpi/ec_sim_serial.c. Says what it did with kprintf; refused
 * (-ENOENT, said) on firmware without the test SSDT. */
void battery_simulate(const char *args);

#endif
