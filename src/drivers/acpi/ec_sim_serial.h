/*
 * ec_sim_serial.h - the test kernel's serial input for the simulated EC
 * (see ec_sim_serial.c). In every other kernel ec_sim_serial_start() is
 * empty.
 */
#ifndef DRIVERS_ACPI_EC_SIM_SERIAL_H
#define DRIVERS_ACPI_EC_SIM_SERIAL_H

/* Test kernel (KOVALEN_TEST_SIM): listen on COM2 for `battery simulate
 * ...` lines. Any other kernel: nothing. */
void ec_sim_serial_start(void);

#endif
