/* nvme.h - NVMe SSDs. See nvme.c. */
#ifndef DRIVERS_NVME_H
#define DRIVERS_NVME_H

#include <stddef.h>
#include <stdint.h>

/* Find NVMe controllers, set up namespace 1 of each as a block device
 * "nvmeN" (read-only unless the boot option "nvme=rw"), and read its
 * partitions. Returns how many disks were set up. */
size_t nvme_init(void);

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

#endif
