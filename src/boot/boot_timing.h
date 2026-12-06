/*
 * boot_timing.h - how long the boot took, step by step, up to the desktop
 * (Boot hardening item 5).
 *
 * Each step is recorded the FIRST time it happens after the kernel
 * started, in milliseconds of uptime (timer_uptime_ms: the firmware's and
 * the boot loader's time before the kernel are not counted). It is logged
 * ("Boot: login screen shown at 2140 ms") and reported through
 * HWINFO_SYSTEM version 4, which the System Monitor shows. A later login
 * or a restarted desktop records nothing: these are the boot's times.
 */
#ifndef BOOT_BOOT_TIMING_H
#define BOOT_BOOT_TIMING_H

#include <stdint.h>
#include "abi/hwinfo.h"

enum boot_step {
    BOOT_STEP_KERNEL_READY      = HWINFO_BOOT_STEP_KERNEL_READY,
    BOOT_STEP_LOGIN_SHOWN       = HWINFO_BOOT_STEP_LOGIN_SHOWN,
    BOOT_STEP_PASSWORD_ACCEPTED = HWINFO_BOOT_STEP_PASSWORD_ACCEPTED,
    BOOT_STEP_DESKTOP_STARTED   = HWINFO_BOOT_STEP_DESKTOP_STARTED,
    BOOT_STEP_DESKTOP_FRAME     = HWINFO_BOOT_STEP_DESKTOP_FRAME,
    BOOT_STEP_DESKTOP_READY     = HWINFO_BOOT_STEP_DESKTOP_READY,
};

/* Record (and log) `step` now, unless it was recorded before. */
void boot_step_reached(enum boot_step step);

/* Every step's time, 0 for "not yet" (HWINFO_BOOT_STEPS entries). */
void boot_steps_get(uint64_t out[HWINFO_BOOT_STEPS]);

/* Tests only: put back what boot_steps_get saved (all zero forgets). */
void boot_steps_set(const uint64_t in[HWINFO_BOOT_STEPS]);

#endif
