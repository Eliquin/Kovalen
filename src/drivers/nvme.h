/* nvme.h - NVMe SSDs. See nvme.c. */
#ifndef DRIVERS_NVME_H
#define DRIVERS_NVME_H

#include <stddef.h>
#include <stdint.h>

/* Find NVMe controllers, set up namespace 1 of each as a block device
 * "nvmeN" (read-only unless the boot option "nvme=rw"), and read its
 * partitions. Returns how many disks were set up. */
size_t nvme_init(void);

/* Power-off: send each disk the normal shutdown notice (no media write);
 * returns how many confirmed it. The disks are unusable after. */
size_t nvme_shutdown_all(void);

/*
 * For the System Monitor (SYS_HWINFO): disk `index` (0, 1, ... in the
 * order they were set up): identity from Identify, and its health from
 * the SMART / Health log page (0x02) and the newest Error Information
 * entry (0x01) - both read-only admin commands, sent at most once a
 * second per disk (a newer call gets the kept answer). -ENODEV past the
 * last disk. May sleep.
 */
struct hwinfo_nvme;
int nvme_describe(size_t index, struct hwinfo_nvme *out);

/* The SMART / Health page (512 bytes) into `out`'s health fields. Pure,
 * for the kernel tests. */
void nvme_parse_smart(const uint8_t page[512], struct hwinfo_nvme *out);

/* ---- for the kernel tests (the first disk only) ----------------------- */

#include <stdint.h>
#include <stdbool.h>

struct nvme_interrupt_info {
    bool     present;               /* there is an NVMe disk               */
    int      mode;                  /* enum pci_msi_mode                   */
    unsigned vectors;
    bool     admin_irq, io_irq;     /* the queues wait for interrupts      */
    uint64_t admin_interrupts, io_interrupts;
    uint64_t commands;              /* sent since boot                     */
    uint64_t sleeps;                /* waits that slept (polled: 1 ms each;
                                       interrupts: until one came)         */
};
void nvme_test_interrupt_info(struct nvme_interrupt_info *out);

/* Switch the first disk's interrupts off and set them up again, the way
 * the boot did - with the proof's interrupt "lost" if `lose_proof`, so
 * the disk must fall back to polling. 0, or -ENODEV (no disk). */
int nvme_test_redo_interrupts(bool lose_proof);

/* The first disk's interrupts as pci_msi keeps them (NULL: no disk), and
 * its block device (to read past the block cache). */
struct pci_msi;
struct block_device;
struct pci_msi *nvme_test_msi(void);
struct block_device *nvme_test_block_device(void);

#endif
