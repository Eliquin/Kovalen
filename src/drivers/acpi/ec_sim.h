/*
 * ec_sim.h - a simulated embedded controller for the test SSDT
 * (tests/acpi/ktest-ssdt.asl), so the battery, the charger and the lid it
 * describes can be changed while the machine runs: by the power KTESTs
 * (battery_test.c) and by root's `battery simulate` (the end-to-end test,
 * tests/battery-test.sh, and the screenshots).
 *
 * It attaches Kovalen's EC driver (ec.c) to \_SB.KEC0 over two "ports" in
 * software, holding the registers the SSDT's EC fields name (ERAM): the
 * firmware's own AML then reads them through the EmbeddedControl region,
 * as on the laptop. Only the test SSDT has \_SB.KEC0 (its _HID KOV0C09):
 * on real firmware it refuses (-ENOENT) and nothing changes.
 */
#ifndef DRIVERS_ACPI_EC_SIM_H
#define DRIVERS_ACPI_EC_SIM_H

#include <stdint.h>
#include <stdbool.h>

/* The SSDT's registers (ERAM). */
#define EC_SIM_BSTS 0x10    /* battery state: 1 discharging, 2 charging (+4 critical) */
#define EC_SIM_BRTE 0x12    /* rate, mW (16 bits)                                   */
#define EC_SIM_BREM 0x14    /* remaining, mWh                                       */
#define EC_SIM_BVLT 0x16    /* voltage, mV                                          */
#define EC_SIM_BFCC 0x18    /* last full charge, mWh                                */
#define EC_SIM_ACIN 0x1A    /* 1: on AC                                             */
#define EC_SIM_LIDS 0x1B    /* 1: lid open                                          */
#define EC_SIM_BCYC 0x1C    /* cycle count                                          */
/* Its events (_Qxx). */
#define EC_SIM_Q_BATTERY 0x50   /* Notify(KBAT, 0x80) */
#define EC_SIM_Q_AC      0x51   /* Notify(KAC0, 0x80) */
#define EC_SIM_Q_LID     0x52   /* Notify(KLID, 0x80) */

/* Attach, with registers that say what the SSDT says without an EC:
 * discharging, 1500 mW, 40000 of 50000 mWh, 11400 mV, unplugged, lid
 * open, 0 cycles. 0, -ENODEV (no AML), -ENOENT (no test SSDT), -EBUSY. */
int  ec_sim_attach(void);
void ec_sim_detach(void);
bool ec_sim_attached(void);
/* A hung EC (true): its status says busy (IBF) forever and it takes no
 * byte, so every transaction times out - the EC circuit breaker's test
 * (ec.c). false: it answers again. */
void ec_sim_stall(bool stalled);

void ec_sim_set8(uint8_t offset, uint8_t value);
void ec_sim_set16(uint8_t offset, uint16_t value);
uint16_t ec_sim_get16(uint8_t offset);

/* Raise event `query`: run its _Qxx now (the test EC has no GPE). */
void ec_sim_event(uint8_t query);

/* The battery at `percent` of its 50000 mWh, discharging at 15 W or
 * charging at 30 W (with `ac`), and the events that tell the kernel. */
void ec_sim_battery_percent(uint32_t percent, bool ac);
/* The lid, and its event. */
void ec_sim_lid(bool open);

#endif
