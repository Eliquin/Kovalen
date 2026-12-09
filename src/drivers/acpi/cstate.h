/*
 * cstate.h - the processors' idle states as the firmware describes them
 * (_OSC/_PDC, then _CST), for the idle loop (arch/x86_64/cpu_idle.h).
 *
 * At boot, after the AML interpreter started (acpi_aml_init):
 *   1. every processor object (Processor, or a Device ACPI0007) is told
 *      what Kovalen does with idle states, the way Linux does it: _OSC
 *      with the processor UUID 4077A616-290C-47BE-9EBD-D87058713953,
 *      revision 1, else the older _PDC, with the capability bits of
 *      Intel's "Processor Vendor-Specific ACPI" document (C1 halt, C1
 *      and C2/C3 by MWAIT ("FFH"), SMP C1/C2/C3 - nothing about P-states
 *      or throttling: Kovalen does neither). Firmware often loads the
 *      tables with _CST only then. Neither method: fine (static _CST).
 *      A method that fails: _CST is not used (the CPUID table stays).
 *   2. the first processor's _CST is read: its "functional fixed
 *      hardware" entries (Intel, class 2: an MWAIT hint), and C1 by `hlt`;
 *      SystemIO entries deeper than C1 are skipped. The latency is the
 *      firmware's; the target residency twice that (Linux's rule).
 *   3. what this processor can do stays (cpu_idle_filter: CPUID leaf 5's
 *      sub-states, ARAT for anything deeper than C1E), and every
 *      processor uses it (one table for all: K201).
 * Nothing is written but what _OSC/_PDC write themselves.
 */
#ifndef DRIVERS_ACPI_CSTATE_H
#define DRIVERS_ACPI_CSTATE_H

#include <stdint.h>
#include "arch/x86_64/cpu_idle.h"

/* Capability bits for _OSC/_PDC (Intel's numbering, as Linux's). */
#define ACPI_PDC_C_C1_HALT      0x0002u
#define ACPI_PDC_SMP_C1PT       0x0008u
#define ACPI_PDC_SMP_C2C3       0x0010u
#define ACPI_PDC_C_C1_FFH       0x0100u
#define ACPI_PDC_C_C2C3_FFH     0x0200u

/* What Kovalen tells the firmware: the C-state bits; the MWAIT ones only
 * when `mwait` (MWAIT present, not idle=halt). */
uint32_t acpi_cstate_caps(bool mwait);

/* Boot (acpi_aml_init): steps 1-3 above. Logs what it found. */
void acpi_cstates_init(void);

/* Tell the processor at `path` (its _OSC, else _PDC) about `caps`:
 * 1 _OSC took it, 2 _PDC took it, -ENOENT neither exists, -EIO the method
 * failed or _OSC answered with an error, -ENODEV no AML, -EINVAL a bad
 * path. */
int acpi_cstate_tell(const char *path, uint32_t caps);

/* Read and parse `path`'s _CST (path is the processor object) into `out`
 * (unfiltered: cpu_idle_filter decides what this processor can do).
 * The number of usable entries, or -ENOENT (no _CST), -EIO, -ENODEV,
 * -EINVAL (not a _CST package). `skipped` (may be NULL): entries left out. */
int acpi_cstate_read(const char *path, struct idle_table *out, uint32_t *skipped);

#endif
