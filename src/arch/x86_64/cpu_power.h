/*
 * cpu_power.h - the processor's clock policy: Intel Speed Shift (HWP),
 * the energy-performance hints, and the power profiles (PLAN.md, K step C).
 *
 * THE OWNER'S RULE (approved 2026-12-09): Kovalen writes exactly three
 * model-specific registers for power, and nothing else:
 *   IA32_PM_ENABLE         0x770  bit 0: switch HWP on (one way: only a
 *                                 reset switches it off again)
 *   IA32_HWP_REQUEST       0x774  bits 7:0 minimum, 15:8 maximum, 23:16
 *                                 desired performance, 31:24 the energy-
 *                                 performance preference (EPP)
 *   IA32_ENERGY_PERF_BIAS  0x1B0  bits 3:0, the energy-performance hint
 * Power limits, voltages, turbo ratios, TjMax, PROCHOT, lock bits,
 * IA32_HWP_REQUEST_PKG, MISC_ENABLE and every other register are never
 * written. cpu_power_wrmsr is the ONE place such a write happens: it
 * refuses any other address, checks CPUID says the register exists
 * (CPUID.06H:EAX bit 7 HWP, bit 10 the EPP field, ECX bit 3 EPB), masks
 * the value to those fields, writes through a #GP-safe wrmsr (a refusal
 * by the processor is a logged error, never a panic) and logs the first
 * write of each register. Programs never name a register: they choose a
 * profile (SYS_POWER_POLICY's POWER_POLICY_CPU_PROFILE).
 *
 * THE PROFILES (from IA32_HWP_CAPABILITIES 0x771, read on each processor:
 * its lowest, most efficient, guaranteed and highest performance)
 *   Power saver   min lowest, max guaranteed (no turbo), EPP 0xC0, EPB 8
 *   Balanced      min lowest, max highest,              EPP 0x80, EPB 6
 *   Performance   min most efficient, max highest,      EPP 0x00, EPB 0
 * Desired performance stays 0 ("the processor decides"). Performance does
 * not pin the minimum at the maximum, so an idle machine stays cool.
 * "Use Power saver on battery" (default on) puts Power saver in force
 * while the power service says the computer runs on its battery.
 *
 * WHERE IT HAPPENS. A register of a processor can only be written by that
 * processor. A change raises a generation number; each processor's timer
 * tick (cpu_power_tick, one comparison otherwise) sees it and applies the
 * profile to itself; the caller applies it to its own processor at once.
 * An idle processor's tick is stopped (tickless idle, drivers/timer.c):
 * it is sent the reschedule IPI, whose handler applies it, and it also
 * looks each time it stops its tick - so the change reaches it within
 * microseconds, never at its stretched tick a second later.
 *
 * WITHOUT HWP (an older processor, a virtual machine): the clock is left
 * to the firmware - no legacy P-state writes (not approved). EPB alone is
 * still set where it exists. Boot option `nohwp`: no write at all.
 */
#ifndef ARCH_X86_64_CPU_POWER_H
#define ARCH_X86_64_CPU_POWER_H

#include <stdint.h>
#include <stdbool.h>
#include "abi/hwinfo.h"

#define MSR_IA32_PM_ENABLE          0x770
#define MSR_IA32_HWP_CAPABILITIES   0x771
#define MSR_IA32_HWP_REQUEST        0x774
#define MSR_IA32_HWP_STATUS         0x777
#define MSR_IA32_ENERGY_PERF_BIAS   0x1B0

/* The EPP and EPB of each profile. */
#define CPU_POWER_EPP_SAVER         0xC0
#define CPU_POWER_EPP_BALANCED      0x80
#define CPU_POWER_EPP_PERFORMANCE   0x00
#define CPU_POWER_EPB_SAVER         8
#define CPU_POWER_EPB_BALANCED      6
#define CPU_POWER_EPB_PERFORMANCE   0

/* What CPUID says (cpu_power_features_now), or what a test pretends. */
struct cpu_power_features {
    bool intel;                 /* "GenuineIntel"                          */
    bool hwp;                   /* CPUID.06H:EAX bit 7                     */
    bool epp;                   /* CPUID.06H:EAX bit 10                    */
    bool epb;                   /* CPUID.06H:ECX bit 3                     */
};
void cpu_power_features_now(struct cpu_power_features *out);

/* ---- the choke point -------------------------------------------------- */

/*
 * May `value` be written to `msr` on a processor with features `f`? The
 * allowlist, CPUID's support and the fields: 0 and the masked value in
 * *masked, or -EPERM (not one of the three registers), -ENODEV (this
 * processor doesn't have it), -EINVAL (IA32_PM_ENABLE without bit 0 -
 * HWP can't be switched off; a request whose minimum is above its
 * maximum). Pure: the KTESTs ask it about every register.
 */
int cpu_power_msr_check(const struct cpu_power_features *f, uint32_t msr, uint64_t value,
                        uint64_t *masked);

/*
 * THE write: cpu_power_msr_check on this processor's CPUID, then the
 * #GP-safe wrmsr, on the CALLING processor (interrupts off, or pinned).
 * 0, the check's error, -EPERM under `nohwp`, or -EIO when the processor
 * refused it (counted and logged). The first write of each register is
 * logged with its value.
 */
int cpu_power_wrmsr(uint32_t msr, uint64_t value);

/* ---- the profiles (pure) ---------------------------------------------- */

struct hwp_caps {
    uint8_t highest, guaranteed, efficient, lowest;
};
struct hwp_request {
    uint8_t min, max, desired, epp;
};

/* IA32_HWP_CAPABILITIES' fields, made consistent (lowest <= efficient <=
 * guaranteed <= highest; a 0 field takes its neighbour's value). False if
 * it can't be used (no highest performance). */
bool cpu_power_caps_decode(uint64_t msr_value, struct hwp_caps *out);
/* The request for `profile` (HWINFO_PROFILE_*); false for an unknown one. */
bool cpu_power_profile_request(uint32_t profile, const struct hwp_caps *caps,
                               struct hwp_request *out);
/* As IA32_HWP_REQUEST's value. */
uint64_t cpu_power_request_value(const struct hwp_request *r);
/* The EPB of `profile`. */
uint32_t cpu_power_profile_epb(uint32_t profile);
/* The profile in force. */
uint32_t cpu_power_effective(uint32_t chosen, bool saver_on_battery, bool on_battery);
/* "Power saver", "Balanced", "Performance". */
const char *cpu_power_profile_name(uint32_t profile);

/* ---- the service ------------------------------------------------------- */

/* At boot, once the other processors run: features, `nohwp`, HWP on and
 * Balanced on every processor. */
void cpu_power_init(void);
/* Every processor's timer tick, reschedule IPI and tick stop (smp.c,
 * timer.c): applies a new profile here. */
void cpu_power_tick(void);

/* SYS_POWER_POLICY, after the caller was checked: 0 or -EINVAL. */
int cpu_power_set_profile(uint32_t profile);
int cpu_power_set_saver_on_battery(bool on);
/* The power service (drivers/acpi/battery.c), at each reading. */
void cpu_power_set_on_battery(bool on_battery);

/* HWINFO_POWER's `cpu` (HWP, the profile; cpu_idle_report adds the idle
 * part). */
void cpu_power_report(struct hwinfo_cpu_power *out);

/* ---- for the KTESTs ---------------------------------------------------- */

/* Only under a hypervisor: let cpu_power_wrmsr write one of the three
 * registers although CPUID says this processor has none (the allowlist
 * and the masks still apply), to make the processor refuse it and see
 * the error come back. Refused (-EPERM) on real hardware. */
int cpu_power_test_write_unsupported(uint32_t msr, uint64_t value);
/* The counts of refused and faulted writes. */
void cpu_power_test_counts(uint32_t *refused, uint32_t *faults);

#endif
