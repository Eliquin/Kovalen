/* xhci.h - USB 3 host controllers (xHCI): keyboards, mice, disks and
 * cameras. See xhci.c. */
#ifndef DRIVERS_USB_XHCI_H
#define DRIVERS_USB_XHCI_H

#include <stddef.h>
#include <stdint.h>

/* Find the xHCI controllers on the PCI bus and start a thread for each,
 * which sets it up and then serves its keyboards and mice. Returns how
 * many were found. Needs pci_init(), the scheduler and the timer. */
size_t xhci_init(void);

/* Controllers given up after they had our rings' addresses: their pages
 * are kept for good, since a controller may still write them (K19). */
uint64_t xhci_controllers_leaked(void);

/* Every USB device the controllers set up (port, speed, ids, class, what
 * it is used as), for the System Monitor. Asks no device anything. */
struct hwinfo_usb;
void xhci_describe(struct hwinfo_usb *out);

/* A USB string descriptor (`got` bytes asked, into a buffer zeroed
 * before the request): its UTF-16LE code units start at desc + 2, and
 * this is how many bytes of them the device sent - up to its length
 * byte, what was asked, and the first 0 unit (where the device's reply
 * ended: no string holds one), whole units only. -1 if it is not a
 * string descriptor. For the serial numbers of disks (K710); pure, for
 * the tests. */
#include <stdbool.h>
int  xhci_string_units(const uint8_t *desc, size_t got);
/* The same as printable ASCII in out[size] (anything else as '?', cut to
 * fit, always ended); false if it is not a string descriptor. */
bool xhci_string_ascii(const uint8_t *desc, size_t got, char *out, size_t size);
/* The same as a disk's serial number (all its units, and the printable
 * form); false (and an empty one) if it is not a string descriptor. */
struct msc_serial;
bool xhci_string_serial(const uint8_t *desc, size_t got, struct msc_serial *out);

/* For the tests (xhci_test.c): set up a pretend controller whose
 * registers are `size` bytes of RAM at `regs`, with no PCI device (so
 * DMA addresses are physical), and give up on it as a real one would be
 * if it fails. Returns XHCI_FAKE_* or -ENOMEM. Pages kept because the
 * controller had their addresses are listed in *kept for the test to
 * free: pretend hardware never writes them. */
#define XHCI_FAKE_SCRATCH 8
struct xhci_fake_pages {
    void    *dcbaa, *erst, *events, *cmd, *scratch_array;
    void    *scratch_pages[XHCI_FAKE_SCRATCH];
    uint32_t scratch_count;
};
enum {
    XHCI_FAKE_RUNNING,                  /* it started (pages freed after)  */
    XHCI_FAKE_FAILED,                   /* given up before the rings       */
    XHCI_FAKE_FAILED_PROGRAMMED,        /* given up after: pages kept      */
};
int xhci_start_fake(volatile uint8_t *regs, size_t size, struct xhci_fake_pages *kept);

/* For the tests: the first controller's interrupts (pci_msi.h) and how
 * often its thread woke up. present = false if there is none (yet). */
#include <stdbool.h>
struct xhci_interrupt_info {
    bool     present;
    int      mode;                      /* enum pci_msi_mode               */
    bool     irq;                       /* the thread waits for interrupts */
    uint64_t interrupts;
    uint64_t wakeups;                   /* the serving thread's loop       */
};
void xhci_test_interrupt_info(struct xhci_interrupt_info *out);

/*
 * Pretend hardware (xhci_test.c): a controller whose registers are `size`
 * bytes of RAM at `regs`, played by a thread of the test, brought up as a
 * real one is; command and abort time limits `timeout_ms`. NULL if it did
 * not start. Then one device on port 1, slot 1 (a disk: bulk endpoints at
 * context indexes 3 and 4; or a boot keyboard: interrupt IN at 3), and
 * the driver's own recovery code run on it. xhci_test_fake_stop frees
 * everything, kept pages included (pretend hardware never writes them).
 */
#include <stdbool.h>
struct xhci;
struct mutex;
struct xhci_fake_status {
    bool     device;                    /* the device is still there      */
    bool     broken;                    /* ...and marked broken           */
    bool     storage_gone;              /* its disk was told it is gone   */
    bool     hid_active;                /* its keyboard endpoint is read  */
    uint32_t hid_pending;               /* report TRBs queued             */
    bool     failed, gone;              /* the controller                 */
    uint32_t resets;
    uint64_t kept_pages;                /* never reused                   */
    uint32_t port_failed;               /* port 1's failed attaches (3: given
                                           up until a replug)             */
    bool     port_resting;              /* port 1 flapped too often (K1070) */
    uint64_t attaches;                  /* attaches tried by port scans   */
};
struct xhci *xhci_test_fake_running(volatile uint8_t *regs, size_t size, uint32_t timeout_ms);
int  xhci_test_fake_device(struct xhci *x, bool keyboard);
/* Write the device's endpoint `dci` state (1 running, 2 halted, 3
 * stopped) into its output context, as the controller would. */
void xhci_test_fake_set_endpoint(struct xhci *x, uint32_t dci, uint32_t state);
bool xhci_test_fake_recover(struct xhci *x, uint32_t dci);         /* recover_endpoint */
uint32_t xhci_test_fake_command(struct xhci *x, uint32_t trb_type); /* its code    */
void xhci_test_fake_hid_event(struct xhci *x, uint32_t code);      /* a report ended */
void xhci_test_fake_turn(struct xhci *x);       /* one turn of the controller's thread */
void xhci_test_fake_status(struct xhci *x, struct xhci_fake_status *out);
struct mutex *xhci_test_fake_lock(struct xhci *x);
struct hwinfo_usb;
void xhci_test_fake_describe(struct xhci *x, struct hwinfo_usb *out);
void xhci_test_fake_stop(struct xhci *x);
/* What the IOMMU does when it stops the controller (K1050). */
void xhci_test_fake_iommu_stop(struct xhci *x);

/*
 * Pretend hardware for cameras (uvc_test.c): a USB Video Class device on
 * port 1 with configuration descriptor `config`, at `speed` (3 high),
 * handed to uvc.c as attach() would; its control transfers answered by
 * `answer` (returns an xHCI completion code: 1 success, 6 STALL). Then
 * xhci_test_fake_iso completes the stream's transfer `skip` after the
 * oldest in flight (UINT32_MAX: an event naming none) with `code` and
 * `bytes` of `data`, as the controller would; -ENOENT when no stream
 * runs. xhci_test_fake_unplug unplugs it.
 */
struct xhci_fake_video {
    bool     camera, configured, active, broken;
    bool     pages;                     /* its ring and buffers allocated  */
    bool     needs_restart;             /* halted, for the thread's turn   */
    uint32_t pending, td_bytes, dci;
    uint32_t endpoint_state;            /* its output context's state      */
    uint64_t completed, missed, overruns, transaction, trb_errors;
    uint32_t restarts, stop_retries, alt0_failures;
    uint32_t bad_trb_control;           /* the refused TRB's last dword    */
    uint32_t bad_trb_low, bad_trb_high; /* ...its address words, as kept   */
    uint32_t bad_slot;                  /* ...its ring slot                */
    uint32_t silent_halts;
    uint64_t streams;
    uint32_t ep[5];                     /* its endpoint context, as configured */
    uint32_t trb_control;               /* the ring's first TRB               */
    uint32_t variant;                   /* the Isoch TRB form (VIDEO FORMS)    */
    uint32_t oldest_control;            /* the oldest queued transfer's TRB    */
    uint32_t ports_off;                 /* broken cameras' ports turned off    */
    uint32_t portsc;                    /* port 1's PORTSC as last written     */
};
int  xhci_test_fake_camera(struct xhci *x, const uint8_t *config, size_t length, uint8_t speed,
                           uint32_t (*answer)(void *context, uint8_t type, uint8_t request,
                                              uint16_t value, uint16_t index, uint8_t *data,
                                              uint16_t length),
                           void *context);
int  xhci_test_fake_iso(struct xhci *x, uint32_t skip, uint32_t code, const void *data,
                        uint32_t bytes);
void xhci_test_fake_video(struct xhci *x, struct xhci_fake_video *out);
/* An event with `code` naming the stream ring's Link TRB (or, with
 * `no_pointer`, no TRB at all), as a controller may report a TRB Error. */
int  xhci_test_fake_iso_link(struct xhci *x, uint32_t code, bool no_pointer);
void xhci_test_fake_unplug(struct xhci *x);
/* K1070: one scan of the ports, as the controller's thread makes on a
 * port change; and the flapping port's limits (re-plugs per window, the
 * still time that ends a rest), shortened for a test. */
void xhci_test_fake_scan(struct xhci *x);
void xhci_test_fake_replug_limits(struct xhci *x, uint32_t max, uint32_t window_ms,
                                  uint32_t quiet_ms);
/* The camera's device breaks (its control endpoint can't be recovered)
 * and the controller's thread retires it, as recover_endpoint's failure
 * would lead to. */
void xhci_test_fake_break_camera(struct xhci *x);

/* K18, the event storm (xhci_test.c): the fake disk's SCSI command as
 * msc.c would send it (storage_command: 0 passed, 1 failed, -EIO,
 * -ENODEV); and the physical address of the device's ring at each
 * context index (0 where it has none), so that hostile events can name
 * TRBs on them. */
int  xhci_test_fake_storage_command(struct xhci *x, const uint8_t *cdb, uint8_t cdb_length,
                                    bool in, void *data, uint32_t length, uint32_t *actual);
void xhci_test_fake_rings(struct xhci *x, uint64_t phys[32]);
/* K1070: one bulk IN transfer of `length` bytes (at most a page) on the
 * fake disk's bulk IN endpoint, as storage_command's data stage runs it:
 * its completion code (CC_SUCCESS 1 for a short one too) and bytes moved;
 * and how many late events naming another transfer's TRB bulk transfers
 * passed over since boot. */
uint32_t xhci_test_fake_bulk_in(struct xhci *x, uint32_t length, uint32_t *actual);
uint64_t xhci_test_stale_bulk_events(void);
/* K1190: a disk's transfer time limit (20 s), shortened for a test. The
 * completion codes the driver makes up: no event in time, device or
 * controller broken, device forgotten while the transfer waited. */
void xhci_test_fake_bulk_timeout(struct xhci *x, uint32_t ms);
/* K1190 F1: the fake disk's last bulk wait: wake-ups that found nothing
 * new (a stale permit on its semaphore). */
uint32_t xhci_test_fake_storage_empty_wakes(struct xhci *x);
#define XHCI_TEST_CC_TIMEOUT 0x100u
#define XHCI_TEST_CC_BROKEN  0x101u
#define XHCI_TEST_CC_GONE    0x102u

/* Where in a DMA run of `room` bytes at physical `phys` a buffer of
 * `want` bytes (at most 64 KiB) starts so that it crosses no 64 KiB
 * boundary (one Data TRB, xHCI 6.4.1): its offset, or SIZE_MAX if none
 * fits. Pure; read_config's rule, and its test. */
size_t xhci_dma_window(uint64_t phys, size_t room, size_t want);

/* For the benchmarks (storage_bench.c): SCSI commands sent to USB disks
 * so far, on every controller; and one No Op command's round trip on the
 * first controller (*ns: from the ring to its completion event). 0,
 * -ENODEV (no controller yet) or -EIO (it did not succeed). */
uint64_t xhci_storage_commands(void);
int xhci_bench_noop(uint64_t *ns);

#endif
