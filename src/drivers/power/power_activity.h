/*
 * power_activity.h - the drivers' activity counters for the power kit
 * (docs/POWER.md): how many commands, transfers, frames and sound
 * periods each kind of device did. ACTIVITY ONLY: no energy is known
 * behind them, but next to the meters they show which device was busy
 * while the battery drew what it drew.
 *
 * ONE LINE IN A DRIVER
 *     power_activity(HWINFO_ACT_NVME_COMMANDS, 1);
 * at the place where the work is known to be done (a completion). Cheap
 * enough for every command: one relaxed atomic add into this processor's
 * own cache line - no lock, no shared line, safe from any context
 * (interrupt handlers included; an add that lands on another CPU's slot
 * after a migration is still atomic). drivers.power's benchmark measures
 * it (src/drivers/power/power_bench.c).
 *
 * The kinds are abi/hwinfo.h's HWINFO_ACT_*; power_activity_read sums
 * the processors' slots for HWINFO_ENERGY.
 */
#ifndef DRIVERS_POWER_POWER_ACTIVITY_H
#define DRIVERS_POWER_POWER_ACTIVITY_H

#include <stdint.h>
#include "abi/hwinfo.h"
#include "arch/x86_64/percpu.h"

struct power_activity_slot {
    uint64_t count[HWINFO_ACT_KINDS];
} __attribute__((aligned(64)));         /* one cache line (or two) per CPU */

extern struct power_activity_slot power_activity_slots[MAX_CPUS];

static inline void power_activity(unsigned kind, uint64_t amount)
{
    if (kind >= HWINFO_ACT_KINDS)
        return;
#ifdef KOVALEN_HOST_FUZZ
    uint32_t cpu = 0;           /* the host fuzzers: no kernel per-CPU block (%gs) */
#else
    uint32_t cpu = this_cpu_index();
#endif
    if (cpu >= MAX_CPUS)
        cpu = 0;
    __atomic_fetch_add(&power_activity_slots[cpu].count[kind], amount, __ATOMIC_RELAXED);
}

/* A command or transfer of `bytes`: one count of `commands` and `bytes`
 * of `bytes_kind` (HWINFO_ACT_NVME_COMMANDS and _NVME_BYTES, ...). */
static inline void power_activity_io(unsigned commands, unsigned bytes_kind, uint64_t bytes)
{
    power_activity(commands, 1);
    power_activity(bytes_kind, bytes);
}

/* Every kind, summed over the processors (out[HWINFO_ACT_MAX]; the
 * entries past HWINFO_ACT_KINDS are zeroed). */
void power_activity_read(uint64_t out[HWINFO_ACT_MAX]);

/* A state a driver sets, not a count: the Wi-Fi firmware's power save
 * (HWINFO_WIFI_PS_*), noted where the driver chooses it. */
void power_note_wifi_power_save(uint32_t mode);
uint32_t power_wifi_power_save(void);

#endif
