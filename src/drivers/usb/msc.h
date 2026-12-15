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

/* REQUEST SENSE's reply (`got` bytes of it) in either format, fixed
 * (0x70/0x71) or descriptor (0x72/0x73): the sense key (0-15) and *asc,
 * or -1 if it is too short or neither. Pure: for the tests and fuzzers. */
int msc_parse_sense(const uint8_t *sense, uint32_t got, uint8_t *asc);

/* For the kernel tests (msc_test.c): flush a disk reached through `t`
 * the way block_sync does (SYNCHRONIZE CACHE, msc.c). *no_cache_sync:
 * in, whether the bridge was known not to have the command; out, whether
 * it is now. Returns what the driver's flush returns. */
int msc_test_flush(const struct msc_transport *t, bool *no_cache_sync);

#endif
