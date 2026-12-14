/*
 * boot_log.h - the boot's report, step by step (boot_log.c). Called by
 * kernel.c in boot order; each logs what its step found.
 */
#ifndef BOOT_BOOT_LOG_H
#define BOOT_BOOT_LOG_H

#include <stddef.h>
#include <stdint.h>

/* Phase 1 (kmain): what the bootloader handed over and the early set-up. */
void boot_log_bootloader(void);
void boot_log_screen(void);
void boot_log_cpu(void);
void boot_log_cpu_tables(void);
void boot_log_physical_memory(void);
void boot_log_virtual_memory(void);

/* Phase 2. */
void boot_log_programs(void);
void boot_log_pci(size_t count);        /* count: pci_init's answer */
/* Starts the parked processors (smp_start_others) and reports how it
 * went; a processor that did not start fails the (optional) stage. */
void boot_log_processors(void);

/* Free physical memory now, in MiB. */
uint64_t boot_log_free_mib(void);

#endif
