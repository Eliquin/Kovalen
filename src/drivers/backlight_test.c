/*
 * backlight_test.c - the real brightness (drivers/backlight.h): the PWM
 * duty's arithmetic, and on QEMU (no Intel GPU, a display without _BCM)
 * that the system call says -ENODEV, so the desktop dims in software.
 */
#include "test/ktest.h"
#include "drivers/backlight.h"
#include "proc/syscall_hwinfo.h"
#include "abi/syscall.h"
#include "lib/errno.h"

KTEST(backlight_intel_duty_keeps_the_floor_and_the_polarity)
{
    KCHECK_EQ(backlight_intel_duty(10000, 100, false), 10000);
    KCHECK_EQ(backlight_intel_duty(10000, 50, false), 5000);
    KCHECK_EQ(backlight_intel_duty(10000, 0, false), 500);     /* never below 5 % */
    KCHECK_EQ(backlight_intel_duty(10000, 2, false), 500);
    KCHECK_EQ(backlight_intel_duty(10000, 150, false), 10000);
    KCHECK_EQ(backlight_intel_duty(10000, 80, true), 2000);    /* inverted PWM */
    KCHECK_EQ(backlight_intel_duty(10, 5, false), 1);          /* never a 0 duty */
}

KTEST(backlight_without_a_way_says_enodev_and_takes_no_bad_value)
{
    KCHECK_EQ(backlight_way(), BACKLIGHT_NONE);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_BACKLIGHT, 60, 0, 0, 0), (uint64_t)-ENODEV);
    KCHECK_EQ(sys_power_policy(POWER_POLICY_BACKLIGHT, 101, 0, 0, 0), (uint64_t)-EINVAL);
    KCHECK_EQ(backlight_set(60), -ENODEV);
}
