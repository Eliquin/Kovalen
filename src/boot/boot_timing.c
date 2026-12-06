/*
 * boot_timing.c - the boot's steps and when each was reached
 * (boot_timing.h).
 */
#include "boot/boot_timing.h"
#include "drivers/timer.h"
#include "lib/klog.h"
#include "lib/string.h"

static uint64_t reached[HWINFO_BOOT_STEPS];

static const char *const step_names[HWINFO_BOOT_STEPS] = {
    [BOOT_STEP_KERNEL_READY]      = "kernel ready",
    [BOOT_STEP_LOGIN_SHOWN]       = "login screen shown",
    [BOOT_STEP_PASSWORD_ACCEPTED] = "password accepted",
    [BOOT_STEP_DESKTOP_STARTED]   = "desktop started",
    [BOOT_STEP_DESKTOP_FRAME]     = "desktop's first frame",
    [BOOT_STEP_DESKTOP_READY]     = "desktop ready",
};

void boot_step_reached(enum boot_step step)
{
    if ((unsigned)step >= HWINFO_BOOT_STEPS)
        return;
    if (__atomic_load_n(&reached[step], __ATOMIC_ACQUIRE) != 0)
        return;                                 /* the common case: cheap */
    uint64_t now = timer_uptime_ms();
    if (now == 0)
        now = 1;                                /* 0 means "not yet" */
    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n(&reached[step], &expected, now, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE))
        return;                                 /* someone else was first */
    klog_info("Boot: %s at %lu ms", step_names[step] ? step_names[step] : "step", now);
}

void boot_steps_get(uint64_t out[HWINFO_BOOT_STEPS])
{
    for (unsigned i = 0; i < HWINFO_BOOT_STEPS; i++)
        out[i] = __atomic_load_n(&reached[i], __ATOMIC_ACQUIRE);
}

void boot_steps_set(const uint64_t in[HWINFO_BOOT_STEPS])
{
    for (unsigned i = 0; i < HWINFO_BOOT_STEPS; i++)
        __atomic_store_n(&reached[i], in[i], __ATOMIC_RELEASE);
}
