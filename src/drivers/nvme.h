/* nvme.h - NVMe SSDs. See nvme.c. */
#ifndef DRIVERS_NVME_H
#define DRIVERS_NVME_H

#include <stddef.h>

/* Find NVMe controllers, set up namespace 1 of each as a block device
 * "nvmeN" (read-only unless the boot option "nvme=rw"), and read its
 * partitions. Returns how many disks were set up. */
size_t nvme_init(void);

#endif
