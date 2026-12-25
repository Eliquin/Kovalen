/*
 * thermal.h - the firmware's temperature sensors, and the read-only
 * firmware view (HWINFO_THERMAL and HWINFO_FIRMWARE, abi/hwinfo.h).
 *
 * WHAT IT READS (through the firmware's AML, aml.h; methods of the
 * read-only list only, acpi_aml_eval_safe)
 *   - every ACPI thermal zone (ThermalZone objects): _TMP, _CRT, _HOT, _STR;
 *     a zone at or above _CRT for two readings in a row shuts the machine
 *     down cleanly; at _HOT it is flagged and logged (thermal.c, CRITICAL
 *     AND HOT);
 *   - every present Intel DPTF sensor (INT3403, and the newer platforms'
 *     INTC1043/INTC1046/INTC1062/INTC10A1 of the same driver): _TMP,
 *     _STR. The Legion 5 15IMH6 has seven (\_SB.PCI0.LPCB.EC0.SEN1-SEN7)
 *     and no thermal zone: its EC runs the fans by itself;
 *   - the first display with a backlight (_BCL): its levels once, _BQC
 *     with the temperatures (at most every 10 s);
 *   - the device list `acpi devices` prints, once after boot and every
 *     10 minutes (it runs _STA).
 * A _TMP answer is validated (HWINFO_THERMAL_MIN_DK..MAX_DK: -50 to
 * 125 C); 0 or anything outside is "not read" (BAD_VALUE), never shown as
 * a temperature. A _TMP that fails is retried later and later (2 s, 4 s,
 * ... up to a minute), so a broken one costs one log line a minute.
 *
 * WHEN (a kernel thread, "acpi thermal", beside the power service's)
 *   every HWINFO_THERMAL_POLL_MS (2 s). Programs read the kept answer:
 *   thermal_read and thermal_firmware_read only copy, under a spinlock -
 *   no AML ever runs in a system call.
 *
 * NEVER WRITTEN: no trip point (_SCP, _PSV), no fan (_FSL, _ON), no MSR.
 * The one exception is the backlight's level: _BCM with one of the
 * display's own _BCL levels, when the brightness slider asks for it
 * (thermal_backlight_set, through drivers/backlight.c) and only when the
 * Intel GPU's own registers can't be used. It runs on the thread, after
 * the call has returned; if _BQC then disagrees, it is never tried again
 * and the desktop dims in software.
 */
#ifndef DRIVERS_ACPI_THERMAL_H
#define DRIVERS_ACPI_THERMAL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/hwinfo.h"

#define THERMAL_RETRY_MAX_MS    60000   /* a failing _TMP: at most this long apart */
#define THERMAL_DEVICES_EVERY_MS 600000 /* the device list again                   */
#define THERMAL_BQC_EVERY_MS    10000   /* the backlight's level again             */

/* Find the sensors and the backlight, read once, start the thread
 * (battery_start's caller, AML running). */
void thermal_start(void);
bool thermal_running(void);

/* HWINFO_THERMAL: the kept answer. */
void thermal_read(struct hwinfo_thermal *out);
/* HWINFO_FIRMWARE: the interpreter's counts and the events now, the
 * device list and the backlight as last read. */
void thermal_firmware_read(struct hwinfo_firmware *out);

/* The backlight through the firmware: can _BCM be used (it exists, the
 * levels were read, it has not failed)? Set: the nearest level to
 * `percent` (0-100), queued for the thread -> 0, -ENODEV, -EINVAL. */
bool thermal_backlight_settable(void);
int  thermal_backlight_set(uint32_t percent);

/* The _BCL level to ask _BCM for, for `percent` (0-100) of brightness:
 * the nearest of `levels` (the list after _BCL's two AC/battery entries),
 * never 0 when a higher level exists. Levels up to 100 are percentages,
 * as ACPI says; a list that goes higher is the hardware's own steps, and
 * `percent` is a share of its highest. (pure) */
uint32_t thermal_bcl_level_for(const uint16_t *levels, uint32_t count, uint32_t percent);
/* Is this _TMP answer (tenths of a kelvin) a temperature? (pure) */
bool thermal_value_ok(uint64_t decikelvin);
/* An _STR answer (a Unicode buffer, as ACPI says, or a string) as
 * printable ASCII in `out`; false if there is nothing printable. (pure) */
bool thermal_name_from_str(const uint8_t *bytes, size_t length, bool is_string, char *out,
                           size_t size);

/* ---- for the KTESTs ---------------------------------------------------------- */

/* Hold the thread (no AML from it); false lets it run again. */
void thermal_test_hold(bool hold);
/* One pass now, in the calling thread, ignoring the retry delays. */
void thermal_test_refresh(void);
/* Read the backlight's level (_BQC) now, in the calling thread, as a pass
 * does (K653: a test makes that thread's allocations fail first). */
void thermal_test_read_backlight(void);
/* Ask for backlight level `level` and run the thread's _BCM step here
 * (the thread held). Returns the level still pending after it (-1: none)
 * and clears it; *gave_up: whether the step gave the firmware's way up
 * (bcm_failed), which is then put back as it was. */
int32_t thermal_test_bcm_step(int32_t level, bool *gave_up);
/* The sensor with this path in the kept answer; false if there is none. */
bool thermal_test_sensor(const char *path, struct hwinfo_thermal_sensor *out);

#endif
