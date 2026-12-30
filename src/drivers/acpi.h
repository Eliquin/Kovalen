/*
 * acpi.h - just enough ACPI to switch the computer off.
 *
 * ACPI is how the firmware describes the machine's power management to the
 * operating system: a set of tables in memory, found from the RSDP. To
 * power off ("soft off", sleep state S5) we need two things:
 *   - the FADT table: which I/O ports control power (PM1a/PM1b control);
 *   - the value to write for S5, which lives in the DSDT table as AML
 *     bytecode: the \_S5_ package. A full AML interpreter is a big project
 *     of its own; we only decode this one well-known pattern, as many small
 *     operating systems do. It works on VMware, VirtualBox, QEMU and most
 *     real PCs.
 */
#ifndef DRIVERS_ACPI_H
#define DRIVERS_ACPI_H

#include <stdbool.h>
#include <stdint.h>

/* Find and check the tables. Prints what it found. Needs the heap and the
 * virtual memory manager. */
void acpi_init(void);

/* Can we power off? */
bool acpi_can_power_off(void);

/* Switch the machine off now. Returns only if that didn't work. Write
 * your data to disk first (storage_shutdown). */
void acpi_power_off(void);

/* K1070: the PM1 control value that enters sleep type `type` (0-7), from
 * the value `now` read from the register: SLP_TYP replaced, SCI_EN and the
 * other bits kept as read, the write-only bits (GBL_RLS, SLP_EN) cleared,
 * SLP_EN set if `enable`. Pure (the tests check it bit by bit). */
uint16_t acpi_pm1_sleep_control(uint16_t now, uint16_t type, bool enable);

/* The \_S5 sleep types this file decoded from the DSDT by itself (the
 * fallback power-off). False if it found none. */
bool acpi_table_s5(uint16_t *type_a, uint16_t *type_b);

/* The FADT's reset register (ACPI 2.0+), if the firmware offers one in
 * I/O space: its port and the value to write. False if there is none.
 * No locks (the NMI watchdog's reset reads it). The reset itself, with
 * the other ways after this one: drivers/platform_reset.h (K1052). */
bool acpi_reset_register(uint16_t *port, uint8_t *value);

/* The ACPI PM timer's I/O port, and whether it counts with 32 bits (else
 * 24). False if the firmware names none. Works before acpi_init(). */
bool acpi_pm_timer(uint16_t *port, bool *wide);

/* Find, map (read-only) and checksum another table by its signature, e.g.
 * "DMAR". NULL if there is none or it is damaged; else its whole length in
 * *length. Unmap it with acpi_table_unmap and that length. Needs the VMM. */
const void *acpi_table_map(const char *signature, uint32_t *length);

/* May an ACPI table lie at [physical, physical + length)? Not in memory
 * the kernel hands out or maps its own way (free RAM, the bootloader's,
 * the kernel, the screen, broken RAM): a root table entry pointing there
 * is wrong or stale, and reading it would show whatever is there now
 * (G6). Reserved, ACPI and NVS memory, and addresses outside the memory
 * map, are allowed. False for a range that is empty or wraps. */
bool acpi_table_place_ok(uint64_t physical, uint64_t length);
void acpi_table_unmap(const void *table, uint32_t length);

/* Every table's header (the root table's tables and the DSDT), for the
 * System Monitor: signature, OEM, revisions, length, whether its sum is
 * right. Read-only; fills out->count and out->tables. */
struct hwinfo_acpi;
void acpi_describe_tables(struct hwinfo_acpi *out);

#endif
