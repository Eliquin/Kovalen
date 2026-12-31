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

/*
 * Kernel tests only (K1050, K1051): a disk "sata-fake" on one pretend
 * port over `regs` (0x80 bytes of RAM played by the test's thread), with
 * the driver's real block operations and DMA buffers; not registered.
 * NULL without memory. ahci_test_fake_gone says whether the driver marked
 * it gone; ahci_test_fake_iommu_stop does what the IOMMU does when it
 * stops the controller; ahci_test_fake_free gives everything back.
 */
struct block_device;
struct block_device *ahci_test_fake_disk(volatile uint8_t *regs);
bool ahci_test_fake_gone(struct block_device *dev);
void ahci_test_fake_iommu_stop(struct block_device *dev);
void ahci_test_fake_free(struct block_device *dev);
/* Whether port_gone reported it (the log and the driver list), and the
 * probe's IDENTIFY run on it as on a port not yet registered (0, or an
 * error with `*why` as setup_port logs it). */
bool ahci_test_fake_gone_reported(struct block_device *dev);
int  ahci_test_fake_probe_identify(struct block_device *dev, const char **why);

/*
 * Kernel tests only (K1078, hot-plug): a pretend controller over `abar`
 * (0x100 + 32 * 0x80 bytes of RAM played by the test's thread) with the
 * ports in `implemented`, set up as at boot, with its hot-plug thread.
 * `interrupts`: the thread waits for ahci_test_fake_interrupt (which runs
 * the interrupt handler) and scans every 30 s; without, it scans every
 * 2 s as on a polled controller. Its disks are registered block devices.
 * ahci_test_controller_disk: whether port `index` holds a registered
 * disk that is not gone, and its name; ahci_test_controller_attached: disks found after the
 * set-up; ahci_test_identity_checks: how often a disk was checked to be
 * the same one; ahci_test_fake_controller_free: everything off the list
 * and given back.
 */
struct ahci_controller;
struct ahci_controller *ahci_test_fake_controller(volatile uint8_t *abar, uint32_t implemented,
                                                  bool interrupts);
void ahci_test_fake_interrupt(struct ahci_controller *h);
bool ahci_test_controller_disk(struct ahci_controller *h, int index, char name[16]);
uint32_t ahci_test_controller_attached(struct ahci_controller *h);
uint32_t ahci_test_identity_checks(struct block_device *dev);
void ahci_test_fake_controller_free(struct ahci_controller *h);
/* (Fresh review r2 of K1078.) ahci_test_controller_kept: gone ports whose
 * lock ahci_shutdown kept, so never freed; ahci_test_controller_ignored:
 * the ports whose device the driver refused (a bit each). */
uint32_t ahci_test_controller_kept(struct ahci_controller *h);
uint32_t ahci_test_controller_ignored(struct ahci_controller *h);

#endif
