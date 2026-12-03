/* ahci.h - the SATA (AHCI) disk driver. See ahci.c. */
#ifndef DRIVERS_AHCI_H
#define DRIVERS_AHCI_H

#include <stddef.h>
#include <stdint.h>

/* Find every AHCI controller (PCI must be scanned already), set up the
 * disks on it and register them as block devices "sata0", "sata1", ...,
 * with their partitions. Needs the scheduler and interrupts running.
 * Returns how many controllers work. */
size_t ahci_init(void);

/* How many interrupts the AHCI controllers have raised (and we handled).
 * The driver also works without them (it polls), so this is how the tests
 * check that interrupts really arrive. */
uint64_t ahci_interrupt_count(void);

#endif
