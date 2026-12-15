/*
 * power_activity.c - the drivers' activity counters (power_activity.h).
 */
#include "drivers/power/power_activity.h"

struct power_activity_slot power_activity_slots[MAX_CPUS];
static uint32_t wifi_power_save;        /* HWINFO_WIFI_PS_UNKNOWN until noted */

void power_activity_read(uint64_t out[HWINFO_ACT_MAX])
{
    for (unsigned k = 0; k < HWINFO_ACT_MAX; k++)
        out[k] = 0;
    for (unsigned cpu = 0; cpu < MAX_CPUS; cpu++)
        for (unsigned k = 0; k < HWINFO_ACT_KINDS; k++)
            out[k] += __atomic_load_n(&power_activity_slots[cpu].count[k], __ATOMIC_RELAXED);
}

void power_note_wifi_power_save(uint32_t mode)
{
    if (mode > HWINFO_WIFI_PS_ON)
        mode = HWINFO_WIFI_PS_UNKNOWN;
    __atomic_store_n(&wifi_power_save, mode, __ATOMIC_RELAXED);
}

uint32_t power_wifi_power_save(void)
{
    return __atomic_load_n(&wifi_power_save, __ATOMIC_RELAXED);
}
