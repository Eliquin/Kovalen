/*
 * power_model.h - the power kit's arithmetic, pure (docs/POWER.md).
 *
 * Everything here works on numbers handed to it: no MSR, no PCI access,
 * no lock, no clock of its own. The kernel feeds it what it read
 * (power_meter.c, power_devices.c); the KTESTs (power_test.c), the host
 * check (tests/host/power_model_test.c) and the host fuzzer
 * (tools/fuzz/storage/fuzz_power.c) feed it made-up and hostile values.
 * It includes nothing but the ABI header, so it builds on the host too.
 *
 *   power_counter_*      a 32-bit RAPL energy register turned into a
 *                        64-bit count: wraps added, long gaps noticed
 *   power_battery_*      the battery as an energy meter: _BST's rate
 *                        integrated over time, the remaining capacity's
 *                        drops, over discharging stretches only
 *   power_share          a part of an energy by a part of a time
 *   power_pc_limit       MSR 0xE2's package C-state limit, decoded
 *   power_decode_function  a PCI function's D-state and PCIe link state
 *                        from its configuration space (hostile data:
 *                        every read bounded, the capability walk too)
 */
#ifndef DRIVERS_POWER_POWER_MODEL_H
#define DRIVERS_POWER_POWER_MODEL_H

#include <stdint.h>
#include <stdbool.h>
#include "abi/hwinfo.h"

/* ------------------------------------------------------ RAPL counters -- */

/* One RAPL energy register as a 64-bit count. Zeroed = not started. */
struct power_counter {
    uint64_t total;             /* counts since the first read             */
    uint64_t last_ms;           /* when it was last read (0: never)        */
    uint32_t last;              /* the register then                       */
    uint32_t wraps;
    bool     started;
    bool     moved;             /* it changed at least once                */
    bool     gap;               /* two reads further apart than wrap_ms    */
};

/*
 * A new read of the register (`raw`'s low 32 bits; the upper half is
 * reserved and ignored) at `now_ms`. The difference to the last read is
 * taken modulo 2^32: one wrap between two reads is added correctly; more
 * than one cannot be seen, so a gap longer than `wrap_ms` (the time the
 * register takes to wrap at the package's highest power, power_wrap_ms)
 * sets `gap`. A read at an earlier time than the last one is ignored.
 */
void power_counter_feed(struct power_counter *c, uint64_t raw, uint64_t now_ms, uint64_t wrap_ms);

/* `units` RAPL counts in microjoules: one count is 1/2^shift J (shift
 * from MSR 0x606 bits 12:8; 0..31). */
uint64_t power_units_to_uj(uint64_t units, uint32_t shift);

/* How long the 32-bit register takes to wrap at `max_mw` (at least 1 W
 * is assumed; ms). At the usual 1/16384 J and 100 W: about 44 minutes. */
uint64_t power_wrap_ms(uint32_t shift, uint64_t max_mw);

/* ------------------------------------------------------------ battery -- */

/* The longest time between two readings that still counts as one
 * stretch: beyond it (a suspended service, a long AML stall) the energy
 * between is not guessed. */
#define POWER_BATTERY_MAX_GAP_MS    (10ull * 60 * 1000)
/* Values beyond these are the firmware's nonsense, treated as unknown. */
#define POWER_BATTERY_MAX_RATE_MW   500000u     /* 500 W                     */
#define POWER_BATTERY_MAX_MWH       10000000u   /* 10 kWh                    */

struct power_battery_sample {
    bool     present;
    bool     discharging;
    uint32_t rate_mw;           /* HWINFO_POWER_UNKNOWN: not given           */
    uint32_t remaining_mwh;     /* HWINFO_POWER_UNKNOWN: not given           */
    uint64_t read_ms;           /* uptime of the _BST it came from (0: none) */
    uint32_t poll_ms;           /* the service's period now (for the report) */
};

struct power_battery {
    struct hwinfo_battery_meter meter;  /* what HWINFO_ENERGY reports       */
    uint64_t integrated_mw_ms;          /* the exact sum (meter's is /3600)  */
    bool     have_prev;
    struct power_battery_sample prev;
};

/* Zero it: no readings yet (the meter's min/max are UNKNOWN). */
void power_battery_init(struct power_battery *b);
/* A reading: a new one (read_ms changed) is counted; the same reading
 * again does nothing. */
void power_battery_feed(struct power_battery *b, const struct power_battery_sample *s);

/* ------------------------------------------------------- attribution -- */

/* energy * part / whole, part clamped to whole; 0 if whole is 0. */
uint64_t power_share(uint64_t energy, uint64_t part, uint64_t whole);

/* --------------------------------------------------- package C-states -- */

/* The package C-state limit in MSR_PKG_CST_CONFIG_CONTROL's bits 3:0, as
 * a number (0: no package C-state, 2 = PC2 ... 10 = PC10; C7s counts as
 * 7), for Skylake and later client models (SDM vol. 4, table 2-39).
 * HWINFO_PC_LIMIT_UNKNOWN for an encoding not listed there, or for an
 * older model (its encoding differs). */
uint32_t power_pc_limit(uint64_t raw, bool skylake_or_later);

/* ------------------------------------------------- PCI power states -- */

/* Read the naturally aligned 32-bit word at `offset` (0..252) of the
 * function's configuration space; false if it could not be read. */
typedef bool (*power_cfg_read_fn)(void *ctx, uint8_t offset, uint32_t *value);

/*
 * Fill `out`'s d_state, pm_flags and link fields (vendor, device, class
 * and the rest are the caller's) from the function's capabilities: the
 * Power Management capability (id 0x01, PCI PM 1.2: PMC, PMCSR) and the
 * PCI Express capability (id 0x10: LNKCAP, LNKCTL, LNKSTS). Every
 * pointer is bounded to 0x40..0xFC and aligned, the walk to 48 steps (a
 * list that loops ends). False if the function reads all ones (powered
 * off or gone): then only status is set (HWINFO_DEVPOWER_GONE).
 */
bool power_decode_function(power_cfg_read_fn read, void *ctx, struct hwinfo_devpower_fn *out);

#endif
