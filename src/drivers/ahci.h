/* ahci.h - the SATA (AHCI) disk driver. See ahci.c. */
#ifndef DRIVERS_AHCI_H
#define DRIVERS_AHCI_H

#include <stdbool.h>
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

/*
 * What a disk's IDENTIFY DEVICE answer (256 little-endian words, the
 * disk's own choice in every bit) says, checked: model and serial number
 * (printable ASCII only, trimmed) and the size in 512-byte sectors (at
 * most 2^48, the largest a command can address). Returns 0, or -ENODEV
 * with `why` set for a disk this driver does not use (no 48-bit
 * addressing, sectors bigger than 512 bytes, size 0). Pure: the host
 * fuzzer (tools/fuzz/storage/fuzz_ahci.c) runs it on any input.
 */
struct ahci_identity {
    char        model[41];
    char        serial[21];
    uint64_t    sectors;
    const char *why;                    /* -ENODEV: the reason         */
};
int ahci_parse_identify(const uint16_t words[256], struct ahci_identity *out);

/* How many ATA commands were issued, on every port (the benchmarks'
 * commands per MiB). */
uint64_t ahci_commands_issued(void);

/* How many ports were given up while their command engine would not
 * stop, so their DMA memory was kept for good (ahci.c, release_port). */
uint64_t ahci_ports_leaked(void);

/* Kernel tests only (ahci_test.c): build a port over `regs` - a 0x80-byte
 * block of ordinary RAM standing in for its registers - with real DMA
 * buffers, and give it up the way a failed setup does. Returns true if the
 * buffers were freed. False if the port "would not stop" and they were
 * kept: then *memory (one page) and *dma (128 KiB) are those buffers, and
 * the test - whose pretend hardware can't use them - frees them itself. */
bool ahci_release_fake_port(volatile uint8_t *regs, void **memory, void **dma);

#endif
