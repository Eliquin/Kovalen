/*
 * sensors.h - the kernel half of the System Monitor: what the hardware
 * says about itself, read without changing anything.
 *
 *   msr_safe.asm      a rdmsr that returns an error instead of crashing
 *   cpu_sensors.c     temperatures, clocks, voltage, energy, throttling
 *                     (model-specific registers, gated by CPUID)
 *   smbios.c          the firmware's inventory table (pure parser, fuzzed
 *                     on the host: tools/fuzz/storage/fuzz_smbios.c)
 *   smbios_source.c   finding and mapping that table
 *   inventory.c       PCI, USB, ACPI, NVMe, interrupts, kernel facts,
 *                     put into the shapes of abi/hwinfo.h
 *   watchdog.c        throttling, corrected machine checks, lockups,
 *                     hung threads, interrupt storms, NVMe warnings
 *                     (watchdog.h)
 *
 * The system call itself (argument checks, permissions, copying out) is
 * src/proc/syscall_hwinfo.c. Every structure is described in
 * src/abi/hwinfo.h.
 *
 * THE ONE RULE
 * This code runs on the owner's real laptop. It only ever READS: no MSR
 * write, no PCI configuration write, no embedded-controller access, no
 * NVMe command but Identify and Get Log Page. Where reading is not
 * possible it says "not available" - it never guesses.
 */
#ifndef DRIVERS_SENSORS_SENSORS_H
#define DRIVERS_SENSORS_SENSORS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "abi/hwinfo.h"

/* ------------------------------------------------------------ msr_safe -- */

/* Read MSR `msr`: 0 and the value, or -EIO if the processor refused it
 * (a #GP, caught through the exception table). Never writes. */
int msr_read_safe(uint32_t msr, uint64_t *value_out);

/* --------------------------------------------------------- cpu_sensors -- */

/* What the processor says about itself, as cpu_sensors_plan() needs it. */
struct cpu_sensor_id {
    bool     intel;             /* "GenuineIntel"                           */
    bool     hypervisor;        /* CPUID: running in a virtual machine      */
    uint32_t family, model;
    uint32_t cpuid6_eax, cpuid6_ecx, cpuid1_ecx;
};

/*
 * Which registers to read on this processor (HWINFO_MSR_* bits): only
 * those CPUID says exist, and the non-architectural ones only on Intel
 * family 6 client models in a known list, never under a hypervisor (it
 * may claim a model and still refuse the model's registers). Pure, so the
 * kernel tests can ask it about a Legion, a VM and an AMD processor.
 */
uint64_t cpu_sensors_plan(const struct cpu_sensor_id *id);

/* Fill in `out` (identity, package registers, every processor's own
 * registers - see abi/hwinfo.h). Asks each processor to read its own
 * registers on its next timer tick and waits a few ticks for the
 * answers; one that does not answer keeps its previous values, without
 * HWINFO_CORE_ANSWERED. May sleep. Never fails. */
void cpu_sensors_read(struct hwinfo_cpu *out);

/* This processor's plan (cpu_sensors_plan of what CPUID says), worked
 * out once. For the watchdog, which reads the thermal registers too. */
uint64_t cpu_sensors_current_plan(void);

/* Called from every processor's local timer interrupt (smp.c): reads this
 * processor's registers if a request is waiting. A comparison otherwise. */
void cpu_sensors_tick(void);

/* ------------------------------------------------------------- smbios -- */

/*
 * The SMBIOS entry point ("_SM_" 32-bit or "_SM3_" 64-bit), checked:
 * anchor, length, checksum. Fills the table's address and size (and the
 * version) and returns true if it is sound.
 */
struct smbios_entry {
    uint64_t table_address;
    uint32_t table_length;      /* 64-bit: the maximum size               */
    uint16_t structures;        /* 32-bit: the count (0: unknown)          */
    uint8_t  major, minor;
    bool     is_64bit;
};
bool smbios_parse_entry(const void *entry, size_t size, struct smbios_entry *out);

/*
 * Parse the structure table (`length` bytes at `table`) into `out`: every
 * length bounded by the table, strings bounded and made printable,
 * at most `max_structures` entries (0 = no limit but the table's end), a
 * damaged entry ends the walk with HWINFO_SMBIOS_DAMAGED set (what came
 * before it is kept). Never reads outside the table. `out`'s header is
 * left alone; the identity part is zeroed first.
 */
void smbios_parse_table(const uint8_t *table, size_t length, uint16_t max_structures,
                        struct hwinfo_smbios *out);

/* Find, map and parse the machine's table (smbios_source.c). Sets
 * out->problem when there is none. May sleep. */
void smbios_read(struct hwinfo_smbios *out);

/* Does [base, base + length) lie only in memory the kernel never hands
 * out (reserved, ACPI, or outside the memory map)? False for an empty
 * range or one that wraps (smbios_source.c). */
bool smbios_firmware_memory(uint64_t base, uint64_t length);

/* For non-root callers: blank the serial numbers and the UUID. */
void smbios_mask(struct hwinfo_smbios *out);

/* ----------------------------------------------------------- inventory -- */

void inventory_acpi(struct hwinfo_acpi *out);
void inventory_pci(struct hwinfo_pci *out);
void inventory_usb(struct hwinfo_usb *out);
/* -ENODEV past the last NVMe disk. */
int  inventory_nvme(uint32_t index, struct hwinfo_nvme *out);
void inventory_interrupts(struct hwinfo_interrupts *out);
void inventory_system(struct hwinfo_system *out);

/* The driver Kovalen has for a PCI device of this kind ("nvme"), or "". */
const char *inventory_driver_for(uint16_t vendor, uint16_t device, uint8_t class_code,
                                 uint8_t subclass, uint8_t prog_if);

#endif
