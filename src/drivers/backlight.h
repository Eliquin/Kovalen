/*
 * backlight.h - the screen's real brightness, for the desktop's slider
 * (SYS_POWER_POLICY's POWER_POLICY_BACKLIGHT, abi/syscall.h).
 *
 * TWO WAYS, tried in this order when the slider first moves:
 *   1. INTEL: the integrated GPU's own backlight PWM (Comet Lake, the
 *      Legion 5 15IMH6's i5-10500H). Used only if everything the firmware
 *      left says it is safe: the iGPU at 00:02.0 decodes memory and holds
 *      the boot picture (it drives the panel, not the NVIDIA card), the
 *      panel's power is on, the PWM is enabled with a frequency, and its
 *      duty is within it. Kovalen then writes only the duty register
 *      (0xC8258), never the enable, the frequency or the panel power.
 *   2. ACPI: the display's _BCM with one of its _BCL levels (thermal.h).
 * Neither: -ENODEV, and the desktop dims in software as before.
 * Never below BACKLIGHT_FLOOR per cent, so the screen never goes dark.
 */
#ifndef DRIVERS_BACKLIGHT_H
#define DRIVERS_BACKLIGHT_H

#include <stdint.h>
#include <stdbool.h>

#define BACKLIGHT_FLOOR 5u

enum backlight_way {
    BACKLIGHT_UNDECIDED = 0,
    BACKLIGHT_NONE,                 /* software dimming only               */
    BACKLIGHT_INTEL,                /* the iGPU's PWM duty                 */
    BACKLIGHT_ACPI,                 /* the firmware's _BCM                 */
};

/* Set the brightness, 0-100 per cent (below the floor: the floor).
 * 0 (set, or queued for the firmware), -ENODEV (no way: dim in
 * software), -EINVAL (over 100). */
int backlight_set(uint32_t percent);

/* The way chosen (deciding it if not yet). */
enum backlight_way backlight_way(void);

/* What the backlight is doing, for the power kit (HWINFO_ENERGY): read
 * only - the way is NOT decided here (that maps registers; the first
 * slider move does it). For the Intel PWM the registers are read again
 * now: the panel's power, the PWM's enable, its duty and frequency (the
 * duty already turned the right way up when the polarity is inverted). */
struct backlight_report {
    enum backlight_way way;
    bool     set;                   /* Kovalen set a level since boot        */
    uint32_t percent;               /* that level (valid when `set`)         */
    bool     read;                  /* INTEL: the registers below were read  */
    bool     panel_on, pwm_on;
    uint32_t duty, frequency;
};
void backlight_report(struct backlight_report *out);

/* The duty for `percent` of a PWM with this frequency, the floor and the
 * polarity applied (pure, for the KTESTs). */
uint32_t backlight_intel_duty(uint32_t frequency, uint32_t percent, bool inverted);

#endif
