/* msc.h - USB disks ("mass storage class"): SCSI commands. See msc.c. */
#ifndef DRIVERS_USB_MSC_H
#define DRIVERS_USB_MSC_H

#include <stdint.h>
#include <stdbool.h>

/* A USB serial number: a string descriptor's code units exactly as the
 * device sent them (at most 126 UTF-16 units: 252 bytes) - what is
 * compared - and a printable form for the log (non-ASCII as '?'). */
#define MSC_SERIAL_BYTES 252
#define MSC_SERIAL_MAX   (MSC_SERIAL_BYTES / 2 + 1)
struct msc_serial {
    uint8_t  bytes[MSC_SERIAL_BYTES];   /* UTF-16LE code units            */
    uint32_t length;                    /* bytes of them (0: none)        */
    char     text[MSC_SERIAL_MAX];      /* printable, with its 0          */
};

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
    /* The device's USB serial number (its iSerialNumber string), length
     * 0 if it has none: one of the things that must match - all of it -
     * before a disk that went away is taken back (msc.c, K710). */
    struct msc_serial serial;
    /* Tests only: a new disk is not announced to storage (not mounted by
     * itself; the test mounts it by hand). */
    bool no_automount;
    /* K1425: nonzero for a stick found in a controller's first port scan
     * at boot - where it is (the controller's PCI address, then the root
     * port), announced with msc_boot_expect before its thread starts. Its
     * name waits for every such stick with a lower number (msc.c, THE
     * NAMES). 0: plugged in later, the next free name at once. */
    uint32_t boot_order;
};

/*
 * Stable names for the sticks present at boot (K1425). A controller
 * calls msc_boot_scan_begin before its first port scan (xhci_init, for
 * every controller, before any thread starts) and msc_boot_scan_end
 * after it; each stick that scan finds is announced with msc_boot_expect
 * (its boot_order) before its thread starts. A stick's name then waits
 * until no scan is still running and every stick with a lower boot_order
 * has its name or gave up - at most MSC_BOOT_NAME_WAIT_MS, so a dead
 * stick never holds up the others. False from msc_boot_expect: no room
 * to track it (the stick is then named at once, as one plugged in later).
 */
#define MSC_BOOT_NAME_WAIT_MS 5000u
void msc_boot_scan_begin(void);
void msc_boot_scan_end(void);
bool msc_boot_expect(uint32_t boot_order);
/* The stick `boot_order` has its name or won't get one (msc_run calls it;
 * a caller whose thread for it couldn't start, too). */
void msc_boot_done(uint32_t boot_order);
/* Tests: the wait's bound (ms; 0 puts MSC_BOOT_NAME_WAIT_MS back); the
 * old value. */
uint32_t msc_test_set_boot_wait_ms(uint32_t ms);

/*
 * The life of one USB disk, run by a thread of its own: wait until the
 * disk is ready (a hard disk takes seconds to spin up), make it a block
 * device "usbN" (read-only unless the boot option "usbdisk=rw"), mount
 * what is on it - and when it is unplugged, unmount and forget it.
 * A disk in use that goes away waits a while to come back, and a disk
 * that appears and is checked to be one of those carries on as it
 * instead of becoming a new one (msc.c, "WHEN THE DISK GOES AWAY FOR A
 * MOMENT", K710). Returns when the transport is no longer used by
 * anything (gone, and the disk lost or taken over by another transport);
 * it may be freed then.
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

/* For the kernel tests of K710 (msc_reattach_test.c): how long a disk in
 * use waits to come back (returns the old value; 0: it never waits); how
 * many disks that looked like a waiting one were refused so far; the
 * disk reached through `t` now, with a reference (block_put it), or
 * NULL; and a disk's state: */
enum { MSC_TEST_ATTACHED, MSC_TEST_GOING, MSC_TEST_WAITING, MSC_TEST_LOST };
uint32_t msc_test_set_reattach_ms(uint32_t ms);
uint64_t msc_test_refusals(void);
struct block_device;
struct block_device *msc_test_device(const struct msc_transport *t);
int      msc_test_state(struct block_device *dev);

#endif
