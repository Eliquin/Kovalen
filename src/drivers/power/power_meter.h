/*
 * power_meter.h - the power kit's kernel half (docs/POWER.md): what
 * draws the battery, and where.
 *
 *   power_model.c      the arithmetic, pure (host-tested and fuzzed)
 *   power_activity.c   the drivers' one-line activity counters
 *   power_meter.c      the meters: RAPL energy (package, cores, graphics,
 *                      DRAM, platform/PSys) as 64-bit counts, the battery
 *                      as an energy meter, MSR 0xE2's package C-state
 *                      limit, the per-program estimate's rounds;
 *                      HWINFO_ENERGY, HWINFO_WAKEUPS, HWINFO_APP_ENERGY
 *   power_devices.c    each PCI function's D-state and its link's ASPM
 *                      state: HWINFO_DEVICE_POWER
 *   power_test.c       KTESTs; power_bench.c: the drivers.power benchmark
 *
 * THE ONE RULE (as src/drivers/sensors/): it only READS. MSR reads
 * through msr_read_safe, configuration space reads only - never a
 * write, never a device woken to be measured. A function the boot option
 * dgpu=off has powered off is not touched at all (power_devices.c).
 *
 * WHO CALLS WHAT
 *   the kernel watchdog, once a second   power_meter_poll(true): reads the
 *                                        meters (RAPL's 32-bit registers
 *                                        wrap after ~40 min at 100 W, so a
 *                                        read a second never misses one)
 *                                        and runs the per-program round -
 *                                        no new wake-up of its own
 *   the battery service, per _BST        power_meter_battery
 *   SYS_HWINFO                           the *_read functions
 */
#ifndef DRIVERS_POWER_POWER_METER_H
#define DRIVERS_POWER_POWER_METER_H

#include <stdint.h>
#include <stdbool.h>
#include "abi/hwinfo.h"

/* Read the meters now; with `round`, also share the package energy since
 * the last round among the programs (at most once every 500 ms: a second
 * caller's round is skipped). May sleep briefly (a mutex). */
void power_meter_poll(bool round);

/* The battery service published `p` (after a reading); its period now is
 * `poll_ms`. Cheap: a copy and some arithmetic under a spinlock. */
void power_meter_battery(const struct hwinfo_power *p, uint32_t poll_ms);

/* HWINFO_ENERGY. `root`: exact; anyone else: the energies coarse (1/16 J
 * steps, refreshed at most every 500 ms - CVE-2020-8694). */
void power_meter_read(struct hwinfo_energy *out, bool root);

/* HWINFO_DEVICE_POWER (power_devices.c). */
void power_devices_read(struct hwinfo_device_power *out);

/* HWINFO_WAKEUPS: every CPU's wake-ups by kind; the kernel's threads'
 * (coarse unless `root`) and the programs' of `uid` (all with `root`). */
void power_wakeups_read(struct hwinfo_wakeups *out, uint32_t uid, bool root);

/* HWINFO_APP_ENERGY: the estimate per program of `uid` (all with
 * `root`), per resource group, the kernel's and the rest. */
void power_app_energy_read(struct hwinfo_app_energy *out, uint32_t uid, bool root);

/* ------------------------------------------------- for the KTESTs ---- */

/* One estimate round as if RAPL had counted `energy_uj` since the last
 * one (QEMU has no RAPL): the same code as the watchdog's round. */
void power_meter_test_round(uint64_t energy_uj);
/* Is the per-program estimate running (RAPL's package counter read)? */
bool power_meter_attribution_on(void);

#endif
