/* msc.h - USB disks ("mass storage class"): SCSI commands. See msc.c. */
#ifndef DRIVERS_USB_MSC_H
#define DRIVERS_USB_MSC_H

#include <stdint.h>
#include <stdbool.h>

/* How to reach the disk: the USB driver's side (bulk-only transport). */
struct msc_transport {
    /*
     * Run one SCSI command: send `cdb`, then move up to `length` bytes into
     * (in) or out of `data`, then get the status. *actual = bytes moved.
     * Returns 0 (the command passed), 1 (it failed: REQUEST SENSE says
     * why), -ENODEV (unplugged) or -EIO (the transport broke, and was
     * reset). Thread context; may sleep.
     */
    int (*command)(void *context, const uint8_t *cdb, uint8_t cdb_length, bool in,
                   void *data, uint32_t length, uint32_t *actual);
    void *context;
    uint32_t max_transfer;          /* bytes per command */
    volatile bool *gone;            /* set (by the USB driver) when unplugged */
    uint16_t vendor, product;
};

/*
 * The life of one USB disk, run by a thread of its own: wait until the
 * disk is ready (a hard disk takes seconds to spin up), make it a block
 * device "usbN" (read-only unless the boot option "usbdisk=rw"), mount
 * what is on it - and when it is unplugged, unmount and forget it.
 * Returns when all that is done; the transport may be freed then.
 */
void msc_run(const struct msc_transport *t);

#endif
