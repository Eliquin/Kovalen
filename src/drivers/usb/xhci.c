/*
 * xhci.c - USB 3 host controllers (xHCI), for keyboards, mice, disks and cameras.
 *
 * THE SHAPE OF xHCI (Intel's eXtensible Host Controller Interface, 1.2)
 * The controller and the driver talk through rings in RAM: arrays of
 * 16-byte TRBs ("Transfer Request Blocks"). Each TRB has a "cycle" bit;
 * the producer flips the value it writes every lap round the ring, so
 * the consumer can tell new TRBs from old ones without any index
 * register. The last TRB of a ring is a "link" back to the start.
 *   - The command ring: we ask the controller to do things ("give me a
 *     device slot", "this device's address", "configure its endpoints").
 *   - One transfer ring per endpoint: we queue data transfers.
 *   - The event ring: the controller reports what finished.
 * A doorbell register tells the controller "look at this ring".
 * Each device gets a slot, and a "device context" in RAM describing it
 * and its endpoints; we fill an "input context" and the controller
 * copies it in when it runs a command.
 *
 * WHAT WE DO WITH IT
 * Keyboards and mice ("HID" class), plugged into the controller's own
 * ports (no external hubs yet). For each one: reset the port, address
 * the device, read its descriptors, pick its HID interfaces, and keep a
 * transfer queued on each interrupt endpoint; every completed transfer
 * is a report for hid.c.
 *
 * INTERRUPTS, OR POLLING
 * One kernel thread per controller does everything, so nothing here
 * needs a lock. With a working MSI-X or MSI interrupt (pci_msi.h: proven
 * at start with a No Op command), the thread sleeps until the event
 * ring's interrupt - or 250 ms, when it looks at the ports anyway (10 ms
 * while a key repeats). Without one ("msi=off", or no interrupt came) it
 * looks at the event ring every 2 ms, as it always did. A keyboard or
 * mouse sends at most one report per 1-10 ms, and while we don't look it
 * simply waits (and a mouse adds up its movement), so nothing is lost.
 * Every wait is bounded, so a lost interrupt only costs a few
 * milliseconds.
 *
 * REAL-HARDWARE DETAILS (that QEMU forgives)
 *  - The BIOS may own the controller (to emulate a PS/2 keyboard); we ask
 *    for it through the "USB legacy support" capability.
 *  - The controller may want "scratchpad" pages of RAM for itself.
 *  - The 64-byte context format (HCCPARAMS1.CSZ).
 *
 * WHEN THINGS GO WRONG (G6)
 *  - An endpoint that stalled or timed out is stopped or reset and its
 *    ring moved past the failed transfer (recover_endpoint), and every one
 *    of those commands must succeed. If one does not, the controller may
 *    still be working on the old transfer and write its data later - into
 *    pages we would hand to the next transfer. So the device is BROKEN: no
 *    command reaches it again, a USB disk on it is reported gone (its
 *    files are unmounted), and at the next turn of the controller's thread
 *    it is forgotten with its pages KEPT, never reused (as a slot that
 *    would not disable; K19 / K67 / NVMe's "dead" rule).
 *  - A command that gets no completion event within its time limit is
 *    aborted (CRCR.CA, xHCI 4.6.1.2) after being turned into a No Op in
 *    the ring - so that a ring restarted at it never runs a command we
 *    gave up on (Linux's xhci-ring.c does the same with cancelled
 *    commands). A ring that will not stop means the controller is broken.
 *  - The controller itself reports its failures in USBSTS: Host System
 *    Error (HSE: it could not reach memory) and Host Controller Error
 *    (HCE: an internal error); a status of all ones means it is gone from
 *    the bus. Every wait looks. A failed controller is RESET by its
 *    thread: every device forgotten with its pages kept, the controller's
 *    own rings and arrays kept too (it had their addresses), then set up
 *    again with new ones as at boot, and its ports scanned: keyboards,
 *    mice and disks come back by themselves. At most three resets; then,
 *    or when it is gone, the controller is left alone.
 *  - The IOMMU stopped the controller's DMA (K1050; iommu.h): its stop
 *    function flags it and wakes every wait; the next look at the
 *    controller (controller_check, at every sleep of every wait) finds it
 *    failed, and its thread gives it up as if gone - every device
 *    forgotten (a disk reads as unplugged), no reset (its bus mastering
 *    is forbidden for this boot).
 *  - A keyboard or mouse report that ends in an error (a STALL, a
 *    transaction error) gets its endpoint recovered and the next report
 *    queued again; more than ten errors in a second and the endpoint is
 *    given up (before G6, the first error stopped it for good). While its
 *    ring is being moved, events for it are ignored (K18).
 *  - What a device controls - every transfer's completion code and
 *    residual length, at any time - is fuzzed in the kernel tests by an
 *    event storm on the pretend controller (xhci_test.c, K18): disks,
 *    keyboards and cameras, also with what only a broken controller would
 *    write.
 *  - A camera's isochronous stream (CAMERAS, below) never ends on a
 *    transfer error: a lost service interval is counted and the picture
 *    it belonged to thrown away. An endpoint that halted or went to its
 *    Error state (a TRB Error) is started again by the controller's
 *    thread, at most three times in ten seconds; a STALL, or more bad
 *    intervals than good ones over a whole second, and the stream is
 *    given up (the camera layer says -EIO to its reader).
 *  - A port whose device keeps connecting and disconnecting (a bad
 *    cable, a device that resets itself, a hostile one making the driver
 *    parse its descriptors again and again) is attached at most
 *    REPLUGS_MAX times in REPLUG_WINDOW_MS (K1070; before, every connect
 *    change started the attach tries afresh, without limit). Past that the
 *    port is RESTING: left alone, the log says why, until it has been
 *    still for REPLUG_QUIET_MS - then the device there is tried again by
 *    itself (unplugging it and waiting does the same).
 *  - xhci_describe (the System Monitor) reads a copy of the device list
 *    kept under a spinlock: the controller's lock may be held for a
 *    command's time limit (seconds, on a failing device), and the System
 *    Monitor must not wait for it.
 *  - A USB disk's transfer (up to 20 s) is waited for WITHOUT the
 *    controller's lock (K1190; DISKS WAIT WITHOUT THE LOCK, below): a
 *    stalled disk no longer holds up the keyboards, the cameras, the port
 *    scan or the other disks.
 */
/*
 * CAMERAS (USB Video Class; uvc.c drives them through usb_video.h)
 * A device with a video function is kept with a copy of its whole
 * configuration descriptor (up to USBV_CONFIG_MAX: one page is not
 * always enough) and handed to uvc.c. Its picture comes on an
 * ISOCHRONOUS IN endpoint (xHCI 4.11.2.5, 6.4.1.3): bus time reserved
 * every service interval, no retries. usbv_stream_start selects the
 * alternate setting uvc.c chose, configures the endpoint (type 5,
 * interval and Max ESIT Payload from its descriptor) and queues
 * USBV_TDS transfers, one Isoch TRB each - one page of buffer per
 * transfer, so no transfer crosses a 64 KiB boundary - every one with
 * SIA (start as soon as possible: the controller schedules each in the
 * next free interval) and IOC, but BEI (no interrupt, the event alone)
 * on 7 of every 8: one interrupt a millisecond at high speed. Each
 * completion event names its TRB: the transfer's bytes go to uvc.c, and
 * the transfer is queued again at once. Transfers between the oldest in
 * flight and the one reported that got no event were lost; so is a
 * transfer reported as a Missed Service Error (the controller could not
 * serve it in its interval). A Ring Overrun (the ring ran empty while
 * the thread was held up) only needs the doorbell again. Per-interval
 * errors (USB Transaction Error, Babble, Data Buffer, Isoch Buffer
 * Overrun, Bandwidth Overrun, Missed Service) lose that interval only:
 * an isochronous endpoint has no retries and goes on (xHCI 4.10.2,
 * 4.11.2.5). After any error the endpoint context's state is read (as
 * Linux's xhci-ring.c does before its halt clean-up): an endpoint left
 * Halted, or in the Error state a TRB Error leaves it in (xHCI 4.8.3), is
 * started again by the controller's thread (recover_video: Reset Endpoint
 * if halted, Set TR Dequeue Pointer past every transfer, all of them
 * queued afresh) - three times in ten seconds at most, then the stream is
 * given up. A TRB Error naming the Link TRB, or no TRB, counts too; and a
 * stream silent for VIDEO_SILENT_MS whose endpoint reads Halted or Error
 * is started again by the same thread (the state may be written back
 * after the event). A STALL (the camera refused) gives it up at once. Every code
 * is counted for `camera report` (struct usbv_stats), with the first TRB
 * the controller refused, word for word.
 *
 * STOPPING (usbv_stream_stop, owner's Legion, 24 December 2026: a stop
 * after a failed stream freed the ring while the controller could still
 * read it; the IOMMU blocked the read, the controller reported a Host
 * System Error and its reset took the system's USB stick with it):
 *  1. the endpoint must be seen not running: Stop Endpoint, and the
 *     endpoint context's state read back. A Context State Error is only
 *     believed when the state says Stopped, Halted or Error; one that
 *     still says Running (a host may answer so when the stop meets the
 *     endpoint starting; Linux's xhci_handle_cmd_stop_ep reads the state
 *     and stops it again for the same reason) is stopped again, a few
 *     times at most;
 *  2. it is dropped (Configure Endpoint, drop flag), which must succeed;
 *  3. only then SET_INTERFACE(0): the camera stops sending, its light
 *     goes off (Linux's usb_set_interface also drops the endpoints before
 *     the request). A refused or unanswered request is tried once more,
 *     then reported; nothing on the controller depends on it any more.
 * If 1 or 2 fails, the device is broken: its pages are kept for good and
 * its port turned off (see WHEN THINGS GO WRONG).
 *
 * STREAM PAGES: the ring and the USBV_TDS buffers are allocated at a
 * camera's first start and then belong to the device: kept between
 * streams (the next start reuses them, after the endpoint was dropped),
 * freed only when its slot is disabled (Disable Slot stops every endpoint
 * of the slot, xHCI 4.6.4), kept for good when it can't be. So no page a
 * camera's endpoint ever had is given back while the slot lives - even a
 * controller that read a dropped endpoint's ring late would find it
 * still mapped and still ours. 65 pages per camera that was used once.
 *
 * The burst counts of the Isoch TRB follow xHCI 4.11.2.3 the way Linux's
 * xhci-ring.c (xhci_get_burst_count, xhci_get_last_burst_packet_count)
 * reads it.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "drivers/usb/xhci.h"
#include "drivers/driver_list.h"
#include "drivers/usb/hid.h"
#include "drivers/usb/msc.h"
#include "drivers/usb/usb_video.h"
#include "drivers/usb/uvc_parse.h"
#include "sync/mutex.h"
#include "lib/errno.h"
#include "drivers/pci.h"
#include "drivers/pci_msi.h"
#include "drivers/timer.h"
#include "sync/semaphore.h"
#include "input/input.h"
#include "abi/input.h"
#include "mm/dma.h"
#include "mm/vmm.h"
#include "mm/memory.h"
#include "mm/kheap.h"
#include "sched/thread.h"
#include "arch/x86_64/cpu.h"
#include "lib/klog.h"
#include "boot/boot_info.h"
#include "lib/string.h"
#include "lib/panic.h"
#include "sync/spinlock.h"
#include "abi/hwinfo.h"
#include "drivers/power/power_activity.h"
#include "drivers/iommu/iommu.h"

/* ------------------------------------------------------- registers -- */

/* Capability registers (from the start of BAR 0). */
#define CAP_LENGTH      0x00    /* byte: where the operational registers start */
#define CAP_HCSPARAMS1  0x04
#define CAP_HCSPARAMS2  0x08
#define CAP_HCCPARAMS1  0x10
#define CAP_DBOFF       0x14
#define CAP_RTSOFF      0x18

/* Operational registers. */
#define OP_USBCMD       0x00
#define OP_USBSTS       0x04
#define OP_PAGESIZE     0x08
#define OP_CRCR         0x18
#define OP_DCBAAP       0x30
#define OP_CONFIG       0x38
#define OP_PORTSC(n)    (0x400 + 0x10 * ((n) - 1))      /* ports count from 1 */

#define CMD_RUN         (1u << 0)
#define CMD_RESET       (1u << 1)
#define CMD_INTE        (1u << 2)                       /* interrupter interrupts on */
#define STS_HALTED      (1u << 0)
#define STS_HSE         (1u << 2)                       /* host system error          */
#define STS_EINT        (1u << 3)                       /* "an interrupter fired", RW1C */
#define STS_NOT_READY   (1u << 11)
#define STS_HCE         (1u << 12)                      /* host controller error      */
#define STS_GONE        0xFFFFFFFFu                     /* all ones: not on the bus   */
#define CRCR_CA         (1u << 2)                       /* command abort              */
#define CRCR_CRR        (1u << 3)                       /* command ring running       */

/* Interrupter 0, in the runtime registers. */
#define IR0_IMAN        0x20
#define IR0_IMOD        0x24
#define IMAN_IP         (1u << 0)                       /* pending, write 1 to clear */
#define IMAN_IE         (1u << 1)                       /* enable */
#define IMOD_40US       160                             /* in 250 ns units */
#define IR0_ERSTSZ      0x28
#define IR0_ERSTBA      0x30
#define IR0_ERDP        0x38
#define ERDP_BUSY       (1u << 3)                       /* "event handler busy", write 1 to clear */

/* PORTSC. */
#define PORT_CONNECTED  (1u << 0)
#define PORT_ENABLED    (1u << 1)
#define PORT_RESET      (1u << 4)
#define PORT_POWER      (1u << 9)
#define PORT_SPEED(v)   (((v) >> 10) & 0xF)
#define PORT_RESET_DONE (1u << 21)
#define PORT_CHANGES    0x00FE0000u                     /* the "...C" bits, write 1 to clear */
#define PORT_CONNECT_CHANGE (1u << 17)                  /* CSC: plugged in or out */
/* Writing PORTSC: keep these bits as they are; every other bit either
 * does something when written as 1 (PED: disable the port!) or is a
 * change bit. (Linux: xhci_port_state_to_neutral.) */
#define PORT_KEEP       0x4E00FFE9u & ~(PORT_ENABLED | PORT_RESET)

/* Speeds (PORTSC and the slot context use the same numbers). */
#define SPEED_FULL      1
#define SPEED_LOW       2
#define SPEED_HIGH      3
#define SPEED_SUPER     4

/* ------------------------------------------------------------- TRBs -- */

struct trb {
    uint64_t param;
    uint32_t status;
    uint32_t control;
};

#define TRB_CYCLE       (1u << 0)
#define TRB_TOGGLE      (1u << 1)       /* link: flip the cycle bit */
#define TRB_SHORT_OK    (1u << 2)       /* ISP: report a short packet */
#define TRB_CHAIN       (1u << 4)       /* the TD goes on in the next TRB */
#define TRB_IOC         (1u << 5)       /* interrupt (= event) on completion */
#define TRB_IMMEDIATE   (1u << 6)       /* IDT: the data is in the TRB */
#define TRB_TYPE(t)     ((uint32_t)(t) << 10)
#define TRB_GET_TYPE(c) (((c) >> 10) & 0x3F)
#define TRB_BEI         (1u << 9)       /* Isoch: no interrupt for this event */
#define TRB_SIA         (1u << 31)      /* Isoch: start as soon as possible */

/* TRB types (xHCI 1.2, table 6-91). K715: Isoch was 17 here, which is
 * the Reset Device command, so the controller refused every camera
 * transfer with a TRB Error; xhci_test.c checks these against its own
 * copy of the table. */
enum {
    TRB_NORMAL = 1, TRB_SETUP = 2, TRB_DATA = 3, TRB_STATUS = 4, TRB_ISOCH = 5, TRB_LINK = 6,
    TRB_NOOP = 8,
    TRB_ENABLE_SLOT = 9, TRB_DISABLE_SLOT = 10, TRB_ADDRESS_DEVICE = 11,
    TRB_CONFIGURE_ENDPOINT = 12, TRB_EVALUATE_CONTEXT = 13, TRB_RESET_ENDPOINT = 14,
    TRB_STOP_ENDPOINT = 15, TRB_SET_DEQUEUE = 16, TRB_NOOP_COMMAND = 23,
    TRB_EV_TRANSFER = 32, TRB_EV_COMMAND = 33, TRB_EV_PORT = 34,
};

/* Completion codes (event TRB status bits 24-31). */
#define CC_SUCCESS      1
#define CC_DATA_BUFFER  2
#define CC_BABBLE       3
#define CC_TRANSACTION  4
#define CC_TRB_ERROR    5               /* a TRB the controller refused     */
#define CC_STALL        6
#define CC_BANDWIDTH    8               /* no bus time for the endpoint     */
#define CC_SHORT        13
#define CC_RING_UNDERRUN 14
#define CC_RING_OVERRUN 15              /* isochronous IN: the ring ran empty */
#define CC_BANDWIDTH_OVERRUN 18
#define CC_MISSED_SERVICE 23            /* an interval the controller missed */
#define CC_STOPPED      26
#define CC_STOPPED_LENGTH 27
#define CC_STOPPED_SHORT 28
#define CC_ISOCH_OVERRUN 31
#define CC_CONTEXT_STATE 19             /* the endpoint was not in the state
                                           the command needs              */
#define CC_RING_STOPPED 24              /* the command ring stopped (abort) */
#define CC_TIMEOUT      0x100           /* ours: no event came */
#define CC_BROKEN       0x101           /* ours: device or controller broken,
                                           nothing was sent                */
#define CC_GONE         0x102           /* ours: the device was forgotten
                                           while a disk's transfer waited  */

/* Endpoint context states (its dword 0, bits 0-2). */
#define EP_DISABLED     0
#define EP_RUNNING      1
#define EP_HALTED       2
#define EP_STOPPED      3
#define EP_ERROR        4

/* Time limits (ms). Tests may shorten the command, abort and bulk ones
 * (xhci_test_fake_running, xhci_test_fake_bulk_timeout). */
#define COMMAND_TIMEOUT_MS  2000
#define BULK_TIMEOUT_MS     20000       /* a disk's transfer (spin-up)     */
#define ABORT_TIMEOUT_MS    5000        /* xHCI 4.6.1.2: the ring must stop */
#define CONTROLLER_RESETS_MAX 3
#define HID_ERRORS_PER_SECOND 10
#define KEPT_LIST_MAX   256             /* pages we remember keeping       */

#define RING_TRBS       256             /* one page */

struct ring {
    volatile struct trb *trbs;
    phys_addr_t phys;
    uint32_t enqueue;
    uint32_t cycle;
    /* TRBs handed over since the controller was last known to have caught
     * up (ring_settled): never a whole ring's worth, or the newest would
     * overwrite ones it has not read. Every user here waits for its
     * transfer (or recovers the ring) before queueing more. */
    uint32_t pending;
};

/* --------------------------------------------------- driver state -- */

#define MAX_DEVICES     16
#define MAX_PORTS       64
#define MAX_HID         4               /* HID interfaces per device */

struct hid_endpoint {
    bool        active;
    bool        needs_recovery;         /* a report ended in an error      */
    bool        recovering;             /* recover_hid is moving its ring:
                                           its events are stale (K18)      */
    uint32_t    error_code;             /* ...this completion code         */
    uint32_t    errors;                 /* in the current second           */
    uint64_t    error_window_ms;        /* when that second began          */
    uint8_t     interface;
    uint8_t     address;                /* endpoint number | 0x80 */
    uint8_t     dci;                    /* device context index = number * 2 + 1 (IN) */
    uint16_t    max_packet;
    uint8_t     interval;               /* bInterval */
    uint16_t    report_length;          /* of the report descriptor */
    struct ring ring;
    uint8_t    *buffer;
    phys_addr_t buffer_phys;
    struct hid_layout layout;
    struct hid_state  state;
};

/* A bulk endpoint (USB disks have one IN, one OUT). */
struct bulk_endpoint {
    uint8_t     address;
    uint8_t     dci;
    uint16_t    max_packet;
    uint8_t     max_burst;              /* SuperSpeed: packets per burst - 1 */
    struct ring ring;
};

#define MSC_PAGES       16              /* 64 KiB per SCSI command */

/* A camera's isochronous stream (CAMERAS). */
#define VIDEO_ERRORS_PER_SECOND 1000    /* bad intervals in a second (and more
                                           than the good ones) end it      */
#define VIDEO_RESTARTS_MAX 3            /* halts started again in...        */
#define VIDEO_RESTART_WINDOW_MS 10000   /* ...this long, else it ends       */
#define VIDEO_STOP_TRIES 4              /* Stop Endpoint while still running */
#define VIDEO_SILENT_MS  200            /* no event this long: is it halted? */
#define VIDEO_IRQ_EVERY  8              /* an interrupt every 8th transfer  */

struct video_stream {
    bool        pages;                  /* ring and buffers allocated (kept
                                           with the device: STREAM PAGES)  */
    bool        configured;             /* the endpoint exists              */
    bool        active;                 /* transfers are queued and read    */
    bool        needs_restart;          /* halted: recover_video's to do    */
    uint32_t    restart_code;           /* ...the code that showed it       */
    uint32_t    restarts;               /* in the current window            */
    uint64_t    restart_window_ms;
    uint8_t     interface, dci, address;
    uint32_t    td_bytes;               /* one service interval's bytes     */
    uint32_t    packets;                /* ...in packets (TDPC)             */
    uint8_t     burst;                  /* packets per burst - 1 (SS)       */
    struct ring ring;
    uint8_t    *buf[USBV_TDS];          /* a page each                      */
    phys_addr_t buf_phys[USBV_TDS];
    phys_addr_t at[USBV_TDS];           /* where each was last queued       */
    uint32_t    head;                   /* the oldest in flight             */
    uint32_t    queued;                 /* transfers queued since start     */
    uint32_t    errors, good;           /* in the current second            */
    bool        ever_good;              /* a transfer completed since start */
    uint8_t     variant;                /* the Isoch TRB form (VIDEO FORMS) */
    uint64_t    last_event_ms;          /* its last event (or its start)    */
    uint64_t    error_window_ms;
    struct usbv_sink sink;
};

struct usb_storage;
struct usbv;

struct usb_device {
    bool        used;
    uint8_t     slot;
    uint8_t     port;
    uint8_t     speed;
    void       *out_ctx;                /* the device context (the controller's) */
    phys_addr_t out_phys;
    void       *in_ctx;                 /* the input context (ours) */
    phys_addr_t in_phys;
    struct ring ep0;
    uint8_t    *buf;                    /* one page for control transfers */
    phys_addr_t buf_phys;
    uint16_t    vendor, product;
    /* From its device descriptor, for the System Monitor. */
    uint8_t     device_class, device_subclass, device_protocol;
    uint16_t    bcd_usb, bcd_device;
    struct hid_endpoint hid[MAX_HID];
    size_t      hid_count;
    /* A disk ("mass storage", bulk-only transport): */
    bool        msc;
    uint8_t     msc_interface;
    struct bulk_endpoint bulk_in, bulk_out;
    uint8_t    *pages[MSC_PAGES];       /* data, a page per TRB */
    phys_addr_t pages_phys[MSC_PAGES];
    /* The command block (CBW, at 0) and status (CSW, at CSW_OFFSET): a
     * page of its own, not d->buf - a disk command waits without `lock`
     * (K1190), and a composite device's camera may use d->buf meanwhile. */
    uint8_t    *msc_buf;
    phys_addr_t msc_buf_phys;
    struct usb_storage *storage;
    struct msc_serial serial;           /* its USB serial number (none: 0) */
    /* A camera (CAMERAS): */
    struct usbv *video;                 /* uvc.c's handle (NULL: none)      */
    uint8_t     video_variant;          /* the Isoch TRB form that this
                                           camera's controller takes (K715) */
    struct uvc_camera *camera;
    struct video_stream stream;
    uint8_t     last_dci;               /* the highest context configured   */
    /* An endpoint could not be recovered (see WHEN THINGS GO WRONG): no
     * command goes to the device again; its thread forgets it, keeping
     * its pages. */
    bool        broken;
    /* ...and may be attached afresh after a port reset (K716: a camera
     * that refused alternate setting 0 - its endpoint was dropped, so it
     * is safe, but only a reset turns its sensor off). */
    bool        reset_port;
};

struct xhci {
    const struct pci_device *pci;
    volatile uint8_t *cap, *op, *rt;
    size_t   cap_size;                  /* bytes mapped at cap (BAR 0) */
    volatile uint32_t *doorbells;
    uint32_t max_slots, max_ports, ctx_size;
    bool     addr64;
    uint64_t *dcbaa;                    /* device context base address array */
    phys_addr_t dcbaa_phys;
    uint64_t *scratch_array;            /* the scratchpad pages' addresses */
    phys_addr_t scratch_array_phys;
    void   **scratch_pages;             /* ours (kmalloc): their pointers  */
    uint32_t scratch_count;             /* how many of them were allocated */
    uint64_t *erst;                     /* event ring segment table        */
    phys_addr_t erst_phys;
    struct ring cmd;
    volatile struct trb *events;
    phys_addr_t events_phys;
    bool     mapped;                    /* cap is our mapping of BAR 0     */
    uint32_t ev_dequeue, ev_cycle;
    uint8_t  port_major[MAX_PORTS + 1]; /* 2 or 3 (USB version), 0 = unknown */
    uint32_t camera_ports_off;          /* camera_port_off (tests)               */
    struct usb_device *port_device[MAX_PORTS + 1];
    uint8_t  port_failed[MAX_PORTS + 1]; /* attempts that failed */
    /* Re-plugs (connect changes) per port in their window, and the port
     * resting after too many (K1070, port_replug_allowed). */
    uint8_t  port_replugs[MAX_PORTS + 1];
    bool     port_resting[MAX_PORTS + 1];
    uint64_t port_window_start[MAX_PORTS + 1];
    uint64_t port_last_replug[MAX_PORTS + 1];
    uint32_t replugs_max, replug_window_ms, replug_quiet_ms;   /* (tests shorten) */
    uint64_t attaches;                  /* attach() calls from port scans  */
    bool     unsupported;               /* attach(): a device we can't use */
    bool     boot_scan;                 /* in its first port scan at boot:
                                         * sticks found get a boot_order
                                         * (K1425, msc.c THE NAMES)        */
    struct usb_device devices[MAX_DEVICES];
    uint32_t keyboards, mice;
    /* Interrupts (pci_msi.h): the handler only wakes whoever waits. */
    struct pci_msi msi;
    bool     irq;                       /* waits may sleep until it comes  */
    struct semaphore wake;
    uint64_t wakeups;                   /* the serving thread's loop turns */
    uint64_t interrupts;                /* counted by the handler          */
    /* Trouble (see WHEN THINGS GO WRONG). */
    bool     failed;                    /* HSE/HCE, or a ring that won't
                                           stop: to be reset              */
    bool     gone;                      /* off the bus, or past its resets:
                                           its registers are not touched  */
    uint32_t resets;
    /* 0, or the enum iommu_stop_reason the IOMMU stopped its DMA for
     * (atomic, set without `lock`: xhci_iommu_stopped). */
    int      iommu_stop;
    uint32_t command_timeout_ms, abort_timeout_ms;
    uint32_t bulk_timeout_ms;           /* a disk's transfer (tests shorten) */
    /* Pages the controller may still write, kept for good: remembered
     * (up to KEPT_LIST_MAX; the rest only counted) so the tests' pretend
     * hardware can have them back. */
    void    *kept[KEPT_LIST_MAX];
    uint32_t kept_count;
    uint64_t kept_total;
    struct usb_storage *test_storage;   /* pretend hardware: its disk's   */
    /* Pretend hardware: a device answering control transfers (the
     * cameras' tests); NULL on every real controller. */
    uint32_t (*test_control)(void *context, uint8_t type, uint8_t request, uint16_t value,
                             uint16_t index, uint8_t *data, uint16_t length);
    void    *test_control_context;
    /* Everything above is used by the controller's thread and, for USB
     * disks, by the threads reading them: one at a time. A disk's thread
     * holds it to queue a transfer and to read its result, never while it
     * waits for the device (K1190, DISKS WAIT WITHOUT THE LOCK). */
    struct mutex lock;
    /* What xhci_describe shows: a copy of the device list, made under
     * `lock` whenever it changes (publish_devices), read under this
     * spinlock alone. */
    struct spinlock summary_lock;
    uint32_t summary_count;
    struct hwinfo_usb_device summary[MAX_DEVICES];
};

static struct xhci *first_controller;  /* for the tests */

/* A USB disk, as its own thread (msc.c) sees it. Outlives the device: it
 * is freed by that thread, after the device is gone. */
struct usb_storage {
    struct xhci *x;
    struct usb_device *d;               /* NULL once unplugged */
    volatile bool gone;
    uint32_t tag;
    struct msc_transport transport;
    /* K1190: the bulk transfer in flight, waited for without `lock`. Set
     * by bulk() under `lock`; whoever reads the event ring (under `lock`)
     * hands the transfer's event over (storage_event). All under `lock`,
     * but `wake`. */
    bool        waiting;                /* its event is wanted              */
    bool        done;                   /* ...and came: in `event`          */
    uint8_t     wait_dci;
    uint32_t    wait_count;
    phys_addr_t wait_at[MSC_PAGES];     /* the transfer's TRBs              */
    struct trb  event;
    /* Upped when the event came, or the device broke or was forgotten.
     * Emptied by bulk() before each transfer: an up for a transfer that
     * ended while its thread was not asleep (most: it reads the event
     * ring itself) is never taken, and a later long wait would otherwise
     * use the pile up in quick wake-ups for nothing (the fresh review of
     * K1190, F1). */
    struct semaphore wake;
    uint32_t    empty_wakes;            /* the last wait's wake-ups for
                                           nothing (tests)                  */
    /* One SCSI command at a time on this disk (K1380): held by
     * storage_command from the CBW to the CSW. `lock` alone no longer
     * serialises them - bulk() lets it go while the device answers
     * (K1190) - and a disk is read by many threads at once (programs'
     * system calls, the block cache's flusher, a stacked vault, the
     * disk's own thread): two commands would share msc_buf, pages[] and
     * the one waiting slot above. Taken before `lock`, never under it. */
    struct mutex command_lock;
};

/* A camera, as uvc.c holds it (usb_video.h). Outlives the device: freed
 * by usbv_release, after the device is gone. */
struct usbv {
    struct xhci *x;
    struct usb_device *d;               /* NULL once unplugged or broken (lock) */
    uint8_t speed;
    struct usbv_stats stats;            /* the last stream's (lock)         */
};

/* ------------------------------------------------------ MMIO access -- */

static inline uint32_t rd32(volatile uint8_t *base, uint32_t offset)
{
    return *(volatile uint32_t *)(base + offset);
}

static inline void wr32(volatile uint8_t *base, uint32_t offset, uint32_t value)
{
    *(volatile uint32_t *)(base + offset) = value;
}

/* 64-bit registers: low half first (xHCI 5.1). */
static inline void wr64(volatile uint8_t *base, uint32_t offset, uint64_t value)
{
    wr32(base, offset, (uint32_t)value);
    wr32(base, offset + 4, (uint32_t)(value >> 32));
}

static inline void barrier(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* Wait (sleeping) until (register & mask) == want, up to ms. */
static bool wait_reg(volatile uint8_t *base, uint32_t offset, uint32_t mask, uint32_t want,
                     uint32_t ms)
{
    uint64_t deadline = timer_deadline_ms(ms);
    for (;;) {
        if ((rd32(base, offset) & mask) == want)
            return true;
        if (timer_ticks() >= deadline)
            return (rd32(base, offset) & mask) == want;
        thread_sleep_ms(1);
    }
}

/* ------------------------------------------------------ DMA memory -- */

/* One zeroed page the controller can reach (below 4 GiB if it only does
 * 32-bit addresses). *phys is the address the CONTROLLER uses (mm/dma.h):
 * with an IOMMU, nothing else exists for it. */
static void *dma_page(struct xhci *x, phys_addr_t *phys)
{
    return dma_alloc_coherent(x->pci, PAGE_SIZE, x->addr64 ? 0 : DMA_32BIT, phys);
}

static void dma_free(void *virt, phys_addr_t phys)
{
    (void)phys;
    dma_free_coherent(virt, PAGE_SIZE);
}

/* ----------------------------------------------------------- rings -- */

static bool ring_init(struct xhci *x, struct ring *r)
{
    void *page = dma_page(x, &r->phys);
    if (page == NULL)
        return false;
    r->trbs = page;
    r->enqueue = 0;
    r->cycle = 1;
    r->pending = 0;
    volatile struct trb *link = &r->trbs[RING_TRBS - 1];
    link->param = r->phys;
    link->status = 0;
    link->control = TRB_TYPE(TRB_LINK) | TRB_TOGGLE;    /* cycle 0: not ours yet */
    return true;
}

/* Put one TRB on a ring; returns its physical address. */
static phys_addr_t ring_push(struct ring *r, uint64_t param, uint32_t status, uint32_t control)
{
    /* Room: the ring holds RING_TRBS - 1 TRBs and a link. Handing over
     * more than that before the controller caught up would overwrite a
     * TRB it has not read yet - a driver bug, never the device's doing. */
    KASSERT(r->trbs != NULL && r->enqueue < RING_TRBS - 1);
    KASSERT(r->pending < RING_TRBS - 2);
    r->pending++;
    volatile struct trb *t = &r->trbs[r->enqueue];
    phys_addr_t at = r->phys + (phys_addr_t)r->enqueue * sizeof(struct trb);
    t->param = param;
    t->status = status;
    barrier();
    t->control = (control & ~TRB_CYCLE) | r->cycle;     /* last: hands it over */
    barrier();
    if (++r->enqueue == RING_TRBS - 1) {
        /* Hand the link TRB over too, then start the next lap. */
        volatile struct trb *link = &r->trbs[RING_TRBS - 1];
        link->control = TRB_TYPE(TRB_LINK) | TRB_TOGGLE | r->cycle;
        barrier();
        r->enqueue = 0;
        r->cycle ^= 1;
    }
    return at;
}

/* Make sure `count` TRBs fit before the link, so a multi-TRB transfer
 * never wraps (a wrapped one would need the chain bit on the link). */
static void ring_reserve(struct ring *r, uint32_t count)
{
    KASSERT(count <= RING_TRBS / 2);
    while (r->enqueue + count > RING_TRBS - 1)
        ring_push(r, 0, 0, TRB_TYPE(TRB_NOOP));
}

/* The controller has read everything on the ring (its transfer or command
 * completed, or the ring was moved past it). */
static void ring_settled(struct ring *r)
{
    r->pending = 0;
}

static void ring_free(struct ring *r)
{
    if (r->trbs != NULL)
        dma_free((void *)r->trbs, r->phys);
    r->trbs = NULL;
}

static void doorbell(struct xhci *x, uint32_t slot, uint32_t target)
{
    barrier();
    x->doorbells[slot] = target;
}

/* --------------------------------------------------------- events -- */

static bool next_event(struct xhci *x, struct trb *out)
{
    volatile struct trb *e = &x->events[x->ev_dequeue];
    uint32_t control = e->control;
    if ((control & TRB_CYCLE) != x->ev_cycle)
        return false;
    barrier();
    out->param = e->param;
    out->status = e->status;
    out->control = control;
    if (++x->ev_dequeue == RING_TRBS) {
        x->ev_dequeue = 0;
        x->ev_cycle ^= 1;
    }
    wr64(x->rt, IR0_ERDP, (x->events_phys + x->ev_dequeue * sizeof(struct trb)) | ERDP_BUSY);
    return true;
}

/* After an interrupt: clear "event handler busy" (EHB) and EINT, or the
 * controller sends no further interrupt. Harmless when nothing came. */
static void interrupt_ack(struct xhci *x)
{
    wr32(x->op, OP_USBSTS, STS_EINT);
    wr64(x->rt, IR0_ERDP, (x->events_phys + x->ev_dequeue * sizeof(struct trb)) | ERDP_BUSY);
}

/* Wait for the interrupt (at most ms), or simply sleep without one. */
static void wait_for_events(struct xhci *x, uint32_t ms)
{
    if (x->irq) {
        if (semaphore_down_timeout(&x->wake, ms) == 0)
            interrupt_ack(x);
    } else {
        thread_sleep_ms(ms);
    }
}

static struct usb_device *device_by_slot(struct xhci *x, uint32_t slot)
{
    for (size_t i = 0; i < MAX_DEVICES; i++)
        if (x->devices[i].used && x->devices[i].slot == slot)
            return &x->devices[i];
    return NULL;
}

static void queue_report(struct xhci *x, struct usb_device *d, struct hid_endpoint *e)
{
    ring_push(&e->ring, e->buffer_phys, e->max_packet,
              TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_SHORT_OK);
    doorbell(x, d->slot, e->dci);
}

/* ---------------------------------------------- camera streams -- */

/* A completion code in words, for the log and `camera report`. */
static const char *cc_words(uint32_t code)
{
    switch (code) {
    case CC_SUCCESS:            return "success";
    case CC_DATA_BUFFER:        return "Data Buffer Error";
    case CC_BABBLE:             return "Babble Detected";
    case CC_TRANSACTION:        return "USB Transaction Error";
    case CC_TRB_ERROR:          return "TRB Error: the controller refused a transfer";
    case CC_STALL:              return "STALL: the device refused";
    case CC_BANDWIDTH:          return "Bandwidth Error";
    case CC_SHORT:              return "short packet";
    case CC_RING_UNDERRUN:      return "Ring Underrun";
    case CC_RING_OVERRUN:       return "Ring Overrun";
    case CC_BANDWIDTH_OVERRUN:  return "Bandwidth Overrun";
    case CC_CONTEXT_STATE:      return "Context State Error";
    case CC_MISSED_SERVICE:     return "Missed Service";
    case CC_RING_STOPPED:       return "Command Ring Stopped";
    case CC_STOPPED:            return "Stopped";
    case CC_ISOCH_OVERRUN:      return "Isoch Buffer Overrun";
    case CC_TIMEOUT:            return "no answer within its time limit";
    case CC_BROKEN:             return "device or controller broken, nothing sent";
    default:                    return "another error";
    }
}

/* The state of endpoint `dci` as the controller last wrote it (its
 * output context, xHCI 6.2.3: EP_DISABLED ... EP_ERROR). */
static uint32_t endpoint_state(struct xhci *x, const struct usb_device *d, uint32_t dci)
{
    volatile uint32_t *ep = (volatile uint32_t *)((uint8_t *)d->out_ctx + dci * x->ctx_size);
    return ep[0] & 7;
}

/* The stream's counters (uvc.c's struct usbv outlives the device). */
static struct usbv_stats *video_stats(struct usb_device *d)
{
    KASSERT(d->video != NULL);
    return &d->video->stats;
}

/*
 * VIDEO FORMS (K715). The Legion's controller refused the very first
 * Isoch TRB of every stream with a TRB Error (code 5), and nothing in it
 * breaks a rule we can find: the TRB and the endpoint context are what
 * xHCI 4.11.2.3, 6.2.3 and 6.4.1.3 ask, and what Linux's xhci-ring.c
 * sends a high-bandwidth high-speed camera (BEI on all but every 8th TD,
 * as its AVOID_BEI for Intel hosts; ISP on IN). So the driver tries the
 * forms that differ in what a host may be picky about, in this order,
 * moving on only when a stream's FIRST transfer is refused (a refusal
 * after good transfers is something else), and keeps the form that
 * works for the device's life:
 *   0  as Linux: ISP, IOC, BEI on all but every 8th;
 *   1  no BEI: an interrupt for every transfer (Linux before 2022 on
 *      Intel hosts: AVOID_BEI meant never);
 *   2  no BEI and no ISP.
 * Each move is logged with the evidence (the event, the endpoint's own
 * context): the owner's photo then says which rule the controller has.
 */
#define VIDEO_FORMS 3

/* Queue transfer `i` of a camera's stream (CAMERAS). */
static void video_queue(struct video_stream *s, uint32_t i)
{
    /* Burst counts (xHCI 4.11.2.3): TBC and TLBPC; below SuperSpeed one
     * burst holds every packet (Linux's xhci-ring.c reads it the same). */
    uint32_t tdpc = s->packets, tbc = 0, tlbpc = tdpc - 1;
    if (s->burst != 0) {
        uint32_t per = s->burst + 1u;
        tbc = (tdpc + per - 1) / per - 1;
        tlbpc = tdpc % per == 0 ? s->burst : tdpc % per - 1;
    }
    s->queued++;
    uint32_t control = TRB_TYPE(TRB_ISOCH) | TRB_SIA | TRB_IOC |
                       (s->variant < 2 ? TRB_SHORT_OK : 0) |
                       (tbc & 3) << 7 | (tlbpc & 15) << 16 |
                       (s->variant == 0 && s->queued % VIDEO_IRQ_EVERY != 0 ? TRB_BEI : 0);
    s->at[i] = ring_push(&s->ring, s->buf_phys[i], s->td_bytes, control);
}

/* Queue every transfer, the oldest first, and ring. The ring must be
 * settled (just set up, or moved past everything by recover_endpoint). */
static void video_queue_all(struct xhci *x, struct usb_device *d)
{
    struct video_stream *s = &d->stream;
    KASSERT(s->ring.pending == 0);
    s->head = 0;
    for (uint32_t i = 0; i < USBV_TDS; i++)
        video_queue(s, i);
    s->active = true;
    s->last_event_ms = timer_uptime_ms();
    doorbell(x, d->slot, s->dci);
}

/* The stream can't go on (see WHEN THINGS GO WRONG): no transfer is
 * queued again, uvc.c is told. Its endpoint is stopped and dropped by
 * usbv_stream_stop; its pages stay with the device (STREAM PAGES). */
static void video_give_up(struct usb_device *d, const char *why, bool refused)
{
    struct video_stream *s = &d->stream;
    s->active = false;
    s->needs_restart = false;
    strlcpy(video_stats(d)->ended, why, sizeof video_stats(d)->ended);
    if (s->sink.failed != NULL)
        s->sink.failed(s->sink.context, why, refused);
}

/* Transfer `i` is over (its bytes delivered, or lost): queue it again. */
static void video_retire(struct video_stream *s, uint32_t i)
{
    KASSERT(s->ring.pending > 0);
    s->ring.pending--;                  /* its TRB was read */
    video_queue(s, i);
}

/* The endpoint halted or went to its Error state: nothing is queued or
 * read until the controller's thread has started it again (recover_video;
 * commands can't run here, inside another command's wait). */
static void video_needs_restart(struct xhci *x, struct usb_device *d, uint32_t code)
{
    struct video_stream *s = &d->stream;
    s->active = false;
    s->needs_restart = true;
    s->restart_code = code;
    s->sink.lost(s->sink.context);
    /* This may run in a disk thread's wait: the controller's thread is
     * woken, not left asleep until its next port scan. Without an
     * interrupt it looks every 2 ms anyway. */
    if (x->irq)
        semaphore_up(&x->wake);
}

/* A TRB Error (code 5): counted, and the first one's TRB kept for the
 * report when the pointer lies anywhere in the ring's page - a transfer,
 * or the Link TRB at its end. Its address is kept as its offset in the
 * page only (the low 12 bits): which page is ours to know, and a physical
 * address has no business in a log (review, 24 December 2026). */
static void video_note_trb_error(struct xhci *x, struct usb_device *d, const struct trb *ev)
{
    struct video_stream *s = &d->stream;
    struct usbv_stats *st = video_stats(d);
    st->trb_errors++;
    if (st->have_bad_trb)
        return;
    phys_addr_t at = (phys_addr_t)ev->param;
    /* The evidence (VIDEO FORMS): the event as the controller wrote it,
     * and the endpoint context as the controller holds it - dwords 0, 1
     * and 4 (2 and 3 are the ring's address). */
    st->bad_event[0] = ev->status;
    st->bad_event[1] = ev->control;
    volatile const uint32_t *ep =
        (volatile const uint32_t *)((const uint8_t *)d->out_ctx + s->dci * x->ctx_size);
    st->bad_ep_ctx[0] = ep[0];
    st->bad_ep_ctx[1] = ep[1];
    st->bad_ep_ctx[2] = ep[4];
    if (at >= s->ring.phys && at < s->ring.phys + PAGE_SIZE && (at & 15) == 0) {
        volatile const struct trb *t = &s->ring.trbs[(at - s->ring.phys) / 16];
        uint64_t param_word = t->param;
        /* The Link TRB points at a ring page, a transfer at a buffer
         * page: either way only the offset is kept. */
        st->bad_trb[0] = (uint32_t)param_word & 0xFFF;
        st->bad_trb[1] = 0;
        st->bad_trb[2] = t->status;
        st->bad_trb[3] = t->control;
        st->bad_slot = (uint32_t)((at - s->ring.phys) / 16);
    } else {
        st->bad_slot = UINT32_MAX;              /* outside the ring (or 0) */
    }
    st->bad_state = endpoint_state(x, d, s->dci);
    st->have_bad_trb = true;
}

/* A completion event of a camera's stream. Controller's lock held. */
static void video_event(struct xhci *x, struct usb_device *d, const struct trb *ev)
{
    struct video_stream *s = &d->stream;
    struct usbv_stats *st = video_stats(d);
    uint32_t code = ev->status >> 24;
    if (code == CC_RING_OVERRUN || code == CC_RING_UNDERRUN) {
        /* The ring ran empty (the thread was held up): every transfer was
         * reported already; the doorbell starts it again. */
        st->ring_overruns++;
        doorbell(x, d->slot, s->dci);
        return;
    }
    if (code == CC_STOPPED || code == CC_STOPPED_LENGTH || code == CC_STOPPED_SHORT)
        return;
    if (code == CC_MISSED_SERVICE && ev->param == 0) {
        /* Missed, without saying which (xHCI 4.10.3.2): the transfers it
         * skipped show up as unreported before the next event. */
        st->missed++;
        s->sink.lost(s->sink.context);
        return;
    }
    s->last_event_ms = timer_uptime_ms();
    /* Which transfer: the oldest in flight, or one after it. */
    uint32_t found = USBV_TDS;
    for (uint32_t k = 0; k < USBV_TDS; k++) {
        uint32_t i = (s->head + k) % USBV_TDS;
        if (s->at[i] == ev->param) {
            found = k;
            break;
        }
    }
    if (found == USBV_TDS) {
        /* Not one of our transfers: a late, stale event - unless it says
         * the endpoint stopped. A TRB Error may name the Link TRB (or no
         * TRB at all), and an endpoint left Halted or in Error ignores
         * every doorbell: ignored, the picture would just stop (review,
         * 24 December 2026). recover_video moves the ring past all and
         * queues every transfer afresh, so no transfer needs matching. */
        if (code == CC_SUCCESS || code == CC_SHORT)
            return;
        uint32_t state = endpoint_state(x, d, s->dci);
        if (code == CC_TRB_ERROR || state == EP_HALTED || state == EP_ERROR) {
            st->last_error_code = code;
            if (code == CC_TRB_ERROR)
                video_note_trb_error(x, d, ev);
            else
                st->other_errors++;
            video_needs_restart(x, d, code);
        }
        return;
    }
    if (found > 0) {
        st->unreported += found;
        s->sink.lost(s->sink.context);
    }
    for (uint32_t k = 0; k < found; k++) {
        video_retire(s, s->head);       /* no event came for these: lost */
        s->head = (s->head + 1) % USBV_TDS;
    }
    uint32_t i = s->head;
    s->head = (s->head + 1) % USBV_TDS;
    uint64_t now = timer_uptime_ms();
    if (now - s->error_window_ms >= 1000) {
        s->error_window_ms = now;
        s->errors = s->good = 0;
    }
    bool ok = code == CC_SUCCESS || code == CC_SHORT;
    if (ok) {
        uint32_t left = ev->status & 0xFFFFFF;
        uint32_t got = left <= s->td_bytes ? s->td_bytes - left : 0;
        st->completed++;
        s->good++;
        s->ever_good = true;
        if (got > 0)
            power_activity_io(HWINFO_ACT_USB_TRANSFERS, HWINFO_ACT_USB_BYTES, got);
        s->sink.payload(s->sink.context, s->buf[i], got);
        if (!s->active)
            return;                     /* the sink gave up meanwhile */
        video_retire(s, i);
        doorbell(x, d->slot, s->dci);
        return;
    }
    st->last_error_code = code;
    if (code == CC_STALL) {
        /* The camera refused: an isochronous endpoint never STALLs unless
         * the device is in trouble (USB 2.0 section 8.5.5). */
        char why[72];
        ksnprintf(why, sizeof why, "the stream's endpoint failed (code %u, STALL)", code);
        video_give_up(d, why, false);
        return;
    }
    switch (code) {
    case CC_MISSED_SERVICE:    st->missed++; break;
    case CC_TRANSACTION:       st->transaction++; break;
    case CC_BABBLE:            st->babble++; break;
    case CC_DATA_BUFFER:       st->data_buffer++; break;
    case CC_ISOCH_OVERRUN:     st->isoch_overrun++; break;
    case CC_BANDWIDTH_OVERRUN: st->bandwidth_overrun++; break;
    case CC_TRB_ERROR:
        video_note_trb_error(x, d, ev);
        break;
    default:                   st->other_errors++; break;
    }
    /* An isochronous endpoint goes on after a lost interval (no retries);
     * one that halted, or a TRB Error's Error state (xHCI 4.8.3), does
     * not: started again by the controller's thread. */
    uint32_t state = endpoint_state(x, d, s->dci);
    if (code == CC_TRB_ERROR || state == EP_HALTED || state == EP_ERROR) {
        /* Its transfer was read (the ring moves past it anyway). */
        video_needs_restart(x, d, code);
        return;
    }
    s->errors++;
    s->sink.lost(s->sink.context);
    if (s->errors > VIDEO_ERRORS_PER_SECOND && s->errors > s->good) {
        char why[72];
        ksnprintf(why, sizeof why, "more than %u bad intervals in a second (last code %u)",
                  VIDEO_ERRORS_PER_SECOND, code);
        video_give_up(d, why, false);
        return;
    }
    if (!s->active)
        return;                         /* the sink gave up meanwhile */
    video_retire(s, i);
    doorbell(x, d->slot, s->dci);
}

static uint64_t stale_bulk_events;      /* passed over by bulk (atomic, K1070) */

/* A disk's thread waiting without `lock` (K1190): wake it to look. */
static void storage_wake(struct usb_storage *s)
{
    if (s != NULL && s->waiting)
        semaphore_up(&s->wake);
}

/*
 * An event for the endpoint a disk's transfer waits on (K1190). It must
 * name one of the transfer's TRBs (K1070, audit 10 drivers: an earlier
 * transfer's late event - one that came after the drain of a time-out's
 * recovery, or a hostile device's - was taken for this one's completion,
 * its length too). A success or short packet naming another TRB is stale:
 * counted and passed over. An error naming another TRB (a TRB Error may
 * name none) still ends the transfer, with nothing counted as moved: the
 * endpoint stopped, and waiting on would only run out the time.
 */
static void storage_event(struct usb_storage *s, const struct trb *ev)
{
    uint32_t code = ev->status >> 24;
    bool ours = false;
    for (uint32_t i = 0; i < s->wait_count; i++)
        if (s->wait_at[i] == ev->param)
            ours = true;
    if (!ours && (code == CC_SUCCESS || code == CC_SHORT)) {
        __atomic_add_fetch(&stale_bulk_events, 1, __ATOMIC_RELAXED);
        return;
    }
    s->event = *ev;
    s->done = true;
    s->waiting = false;
    semaphore_up(&s->wake);
}

/* An event nobody is waiting for under `lock`: a report arrived, a disk's
 * transfer ended (its thread waits without the lock, K1190), or a port
 * changed. May run inside any wait (wait_event), so it only notes what
 * needs commands - the controller's thread does those (recover_hid). */
static void handle_event(struct xhci *x, const struct trb *ev)
{
    if (TRB_GET_TYPE(ev->control) != TRB_EV_TRANSFER)
        return;                         /* port changes: the port scan sees them */
    uint32_t slot = ev->control >> 24;
    uint32_t dci = (ev->control >> 16) & 0x1F;
    uint32_t code = ev->status >> 24;
    struct usb_device *d = device_by_slot(x, slot);
    if (d == NULL || d->broken)
        return;
    if (d->stream.active && d->stream.dci == dci) {
        video_event(x, d, ev);
        return;
    }
    if (d->storage != NULL && d->storage->waiting && d->storage->wait_dci == dci) {
        storage_event(d->storage, ev);
        return;
    }
    for (size_t i = 0; i < d->hid_count; i++) {
        struct hid_endpoint *e = &d->hid[i];
        if (!e->active || e->dci != dci || e->needs_recovery || e->recovering)
            continue;
        ring_settled(&e->ring);         /* its one transfer is over */
        if (code == CC_SUCCESS || code == CC_SHORT) {
            uint32_t left = ev->status & 0xFFFFFF;
            uint32_t got = left <= e->max_packet ? e->max_packet - left : 0;
            hid_decode(&e->layout, &e->state, e->buffer, got);
            power_activity_io(HWINFO_ACT_USB_TRANSFERS, HWINFO_ACT_USB_BYTES, got);
            queue_report(x, d, e);
        } else {
            /* The endpoint is halted now: recovered by the thread. */
            e->needs_recovery = true;
            e->error_code = code;
        }
        return;
    }
}

/* Key repeat: held keys repeat on time, also while a disk command waits. */
static void tick_keyboards(struct xhci *x)
{
    for (size_t i = 0; i < MAX_DEVICES; i++)
        for (size_t j = 0; x->devices[i].used && j < x->devices[i].hid_count; j++)
            hid_tick(&x->devices[i].hid[j].state);
}

/*
 * Is the controller still well (see WHEN THINGS GO WRONG)? Reads USBSTS:
 * all ones - gone; HSE or HCE - failed, to be reset by its thread. False
 * (and logged once) when it is not. Lock held.
 */
static bool controller_check(struct xhci *x)
{
    if (x->failed || x->gone)
        return false;
    if (__atomic_load_n(&x->iommu_stop, __ATOMIC_ACQUIRE) != 0) {
        /* Failed, to be given up by its thread (controller_restart) -
         * which then forgets its devices. Not `gone` here: a thread
         * that finds a controller gone leaves it alone. */
        x->failed = true;
        return false;
    }
    uint32_t sts = rd32(x->op, OP_USBSTS);
    if (sts == STS_GONE) {
        x->failed = x->gone = true;
        klog_fail("USB: the controller is gone from the bus (its registers read all ones)");
        return false;
    }
    if (sts & (STS_HSE | STS_HCE)) {
        x->failed = true;
        klog_warn("USB: the controller reports a %s; it will be reset",
                  (sts & STS_HSE) ? "host system error (it could not reach memory)"
                                  : "host controller error");
        return false;
    }
    return true;
}

/* Wait for one particular event, handling the others meanwhile. False
 * after `ms`, or at once when the controller failed. */
static bool wait_event(struct xhci *x, uint32_t type, uint32_t slot, uint32_t dci,
                       uint64_t trb, struct trb *out, uint32_t ms)
{
    if (x->failed)
        return false;
    uint64_t deadline = timer_deadline_ms(ms);
    /* Most transfers finish in microseconds: look again at once for a
     * little while, then once a millisecond (a disk read of 64 KiB would
     * otherwise always cost a whole sleep). */
    uint32_t spins = 0;
    for (;;) {
        struct trb ev;
        while (next_event(x, &ev)) {
            uint32_t t = TRB_GET_TYPE(ev.control);
            bool match = t == type &&
                (type == TRB_EV_COMMAND ? ev.param == trb
                 : (ev.control >> 24) == slot && ((ev.control >> 16) & 0x1F) == dci);
            if (match) {
                *out = ev;
                return true;
            }
            handle_event(x, &ev);
        }
        if (timer_ticks() >= deadline)
            return false;
        if (spins < 20000) {
            spins++;
            cpu_relax();
            continue;
        }
        /* About to sleep: is the controller still there and well? (Once
         * per sleep: a register read is a round trip over PCIe.) */
        if (!controller_check(x))
            return false;
        tick_keyboards(x);
        /* Without interrupts: look again in 1 ms. With them: when one
         * comes, or after 5 ms (a lost one costs no more). */
        wait_for_events(x, x->irq ? 5 : 1);
    }
}

/* ------------------------------------------------------- commands -- */

/*
 * A command got no completion event in time: stop the command ring
 * (CRCR.CA, xHCI 4.6.1.2). The command is first made a No Op in place -
 * if the controller never fetched it, the ring restarts AT it with our
 * next doorbell, and must not run what we gave up on. The controller
 * then reports the aborted command (Command Aborted) and the ring's stop
 * (Command Ring Stopped); we wait for that event. A ring that won't stop
 * (no event, CRCR.CRR still set when the time is up): the controller is
 * failed (reset by its thread).
 */
static void abort_command(struct xhci *x, phys_addr_t at)
{
    volatile struct trb *t = &x->cmd.trbs[(at - x->cmd.phys) / sizeof(struct trb)];
    uint32_t cycle = t->control & TRB_CYCLE;
    t->param = 0;
    t->status = 0;
    barrier();
    t->control = TRB_TYPE(TRB_NOOP_COMMAND) | cycle;
    barrier();
    /* Not running (the doorbell never got through): nothing to stop; the
     * No Op is what runs at the next doorbell. */
    if (!(rd32(x->op, OP_CRCR) & CRCR_CRR))
        return;
    wr32(x->op, OP_CRCR, CRCR_CA);      /* the pointer is ignored while it runs */
    wr32(x->op, OP_CRCR + 4, 0);
    /* The stop is reported by a Command Ring Stopped completion (Linux
     * waits for the same event); a controller that cleared CRR without
     * one is believed too, once the time is up. */
    uint64_t deadline = timer_deadline_ms(x->abort_timeout_ms);
    for (;;) {
        struct trb ev;
        bool stopped = false;
        while (next_event(x, &ev)) {
            if (TRB_GET_TYPE(ev.control) == TRB_EV_COMMAND &&
                (ev.status >> 24) == CC_RING_STOPPED)
                stopped = true;
            else
                handle_event(x, &ev);
        }
        if (stopped)
            break;
        if (!controller_check(x))
            return;
        if (timer_ticks() >= deadline) {
            if (rd32(x->op, OP_CRCR) & CRCR_CRR) {
                x->failed = true;
                klog_warn("USB: the command ring did not stop after a command timed out; "
                          "the controller will be reset");
                return;
            }
            break;
        }
        thread_sleep_ms(1);
    }
    ring_settled(&x->cmd);
}

/* Run a command; returns its completion code (CC_TIMEOUT if none came,
 * CC_BROKEN if the controller failed before). */
static uint32_t command(struct xhci *x, uint64_t param, uint32_t control, uint32_t *slot)
{
    if (x->failed)
        return CC_BROKEN;
    phys_addr_t at = ring_push(&x->cmd, param, 0, control);
    doorbell(x, 0, 0);
    struct trb ev;
    if (!wait_event(x, TRB_EV_COMMAND, 0, 0, at, &ev, x->command_timeout_ms)) {
        if (!x->failed)
            abort_command(x, at);
        return CC_TIMEOUT;
    }
    ring_settled(&x->cmd);
    if (slot != NULL)
        *slot = ev.control >> 24;
    return ev.status >> 24;
}

static volatile uint32_t *in_ctx(struct xhci *x, struct usb_device *d, uint32_t index)
{
    return (volatile uint32_t *)((uint8_t *)d->in_ctx + index * x->ctx_size);
}

/* A device's endpoint could not be brought back: see WHEN THINGS GO WRONG.
 * A disk on it is told at once (its reads fail from now on). */
static void device_broken(struct usb_device *d, uint32_t dci, const char *what, uint32_t code)
{
    if (!d->broken)
        klog_warn("USB: device %04x:%04x on port %u: %s of endpoint %u failed (code %u); "
                  "the device is no longer used", d->vendor, d->product, d->port, what, dci,
                  code);
    d->broken = true;
    if (d->storage != NULL) {
        d->storage->gone = true;
        storage_wake(d->storage);       /* its transfer ends now (K1190) */
    }
}

/*
 * After an error (e.g. a STALL), an endpoint is "halted": reset it and
 * move its ring past the failed transfer. After a timeout it is still
 * running, waiting for the device: stop it first. Every command must
 * succeed; a CONTEXT STATE error means the endpoint changed state under
 * us (a late completion halted it while we stopped it), so its state is
 * read again - a few times at most. True when the ring is safe to use
 * again; false: the device is broken (device_broken).
 */
static bool recover_endpoint(struct xhci *x, struct usb_device *d, uint32_t dci, struct ring *r)
{
    if (d->broken)
        return false;
    volatile uint32_t *ep = (volatile uint32_t *)((uint8_t *)d->out_ctx + dci * x->ctx_size);
    uint32_t target = dci << 16 | (uint32_t)d->slot << 24;
    uint32_t state = ep[0] & 7;
    for (int look = 0; look < 4 && state != EP_STOPPED && state != EP_ERROR; look++) {
        uint32_t code;
        const char *what;
        if (state == EP_HALTED) {
            what = "a reset";
            code = command(x, 0, TRB_TYPE(TRB_RESET_ENDPOINT) | target, NULL);
        } else if (state == EP_RUNNING) {
            what = "a stop";
            code = command(x, 0, TRB_TYPE(TRB_STOP_ENDPOINT) | target, NULL);
        } else {
            device_broken(d, dci, "the recovery (endpoint disabled)", state);
            return false;
        }
        if (code != CC_SUCCESS && code != CC_CONTEXT_STATE) {
            device_broken(d, dci, what, code);
            return false;
        }
        state = ep[0] & 7;
    }
    if (state != EP_STOPPED && state != EP_ERROR) {
        device_broken(d, dci, "the recovery (the endpoint did not stop)", state);
        return false;
    }
    phys_addr_t next = r->phys + (phys_addr_t)r->enqueue * sizeof(struct trb);
    uint32_t code = command(x, next | r->cycle, TRB_TYPE(TRB_SET_DEQUEUE) | target, NULL);
    if (code != CC_SUCCESS) {
        device_broken(d, dci, "moving the ring", code);
        return false;
    }
    ring_settled(r);
    return true;
}

/* A control transfer on endpoint 0, data in/out of d->buf. Returns the
 * completion code. */
static uint32_t control_into(struct xhci *x, struct usb_device *d, uint8_t type,
                             uint8_t request, uint16_t value, uint16_t index, uint16_t length,
                             phys_addr_t data);

static uint32_t control(struct xhci *x, struct usb_device *d, uint8_t type, uint8_t request,
                        uint16_t value, uint16_t index, uint16_t length)
{
    return control_into(x, d, type, request, value, index, length, d->buf_phys);
}

/* The same, with the data stage in/out of `data` (d->buf, or a bigger
 * buffer for a long configuration descriptor). */
static uint32_t control_into(struct xhci *x, struct usb_device *d, uint8_t type,
                             uint8_t request, uint16_t value, uint16_t index, uint16_t length,
                             phys_addr_t data)
{
    if (d->broken || x->failed)
        return CC_BROKEN;
    if (x->test_control != NULL)                /* pretend hardware only */
        return x->test_control(x->test_control_context, type, request, value, index, d->buf,
                               length);
    /* One Data TRB: never across a 64 KiB boundary (xHCI 6.4.1). */
    KASSERT(length == 0 || (data >> 16) == ((data + length - 1) >> 16));
    bool in = (type & 0x80) != 0;
    uint64_t setup = type | (uint64_t)request << 8 | (uint64_t)value << 16 |
                     (uint64_t)index << 32 | (uint64_t)length << 48;
    uint32_t transfer_type = length == 0 ? 0 : in ? 3 : 2;

    ring_reserve(&d->ep0, 3);
    ring_push(&d->ep0, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IMMEDIATE | transfer_type << 16);
    if (length != 0)
        ring_push(&d->ep0, data, length, TRB_TYPE(TRB_DATA) | (in ? 1u << 16 : 0));
    ring_push(&d->ep0, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC |
              (length != 0 && in ? 0 : 1u << 16));
    doorbell(x, d->slot, 1);

    struct trb ev;
    if (!wait_event(x, TRB_EV_TRANSFER, d->slot, 1, 0, &ev, 1000)) {
        /* Not left queued: a late answer would be taken for the next
         * request's, and its data stage would land in d->buf (audit 2). */
        if (recover_endpoint(x, d, 1, &d->ep0))
            while (wait_event(x, TRB_EV_TRANSFER, d->slot, 1, 0, &ev, 5))
                ;
        return CC_TIMEOUT;
    }
    uint32_t code = ev.status >> 24;
    if (code == CC_SHORT)
        code = CC_SUCCESS;
    if (code != CC_SUCCESS) {
        /* The transfer's other TRBs may still report: drain them. */
        if (recover_endpoint(x, d, 1, &d->ep0))
            while (wait_event(x, TRB_EV_TRANSFER, d->slot, 1, 0, &ev, 5))
                ;
    } else {
        ring_settled(&d->ep0);
    }
    return code;
}

static uint32_t get_descriptor(struct xhci *x, struct usb_device *d, uint8_t kind,
                               uint8_t index, uint16_t interface, uint16_t length)
{
    uint8_t type = kind == 0x22 ? 0x81 : 0x80;     /* HID report: to the interface */
    memset(d->buf, 0, length);
    return control(x, d, type, 6, (uint16_t)(kind << 8 | index), interface, length);
}

/* ----------------------------------------------------------- ports -- */

static uint32_t port_read(struct xhci *x, uint32_t port)
{
    return rd32(x->op, OP_PORTSC(port));
}

static void port_write(struct xhci *x, uint32_t port, uint32_t value)
{
    wr32(x->op, OP_PORTSC(port), value);
}

static void port_clear_changes(struct xhci *x, uint32_t port)
{
    uint32_t v = port_read(x, port);
    if (v & PORT_CHANGES)
        port_write(x, port, (v & (PORT_KEEP)) | (v & PORT_CHANGES));
}

/* Reset a port (USB 2 ports need it to become enabled). */
static bool port_reset(struct xhci *x, uint32_t port)
{
    uint32_t v = port_read(x, port);
    port_write(x, port, (v & (PORT_KEEP)) | PORT_RESET);
    uint64_t deadline = timer_deadline_ms(500);
    while (!(port_read(x, port) & PORT_RESET_DONE) && timer_ticks() < deadline)
        thread_sleep_ms(1);
    port_clear_changes(x, port);
    thread_sleep_ms(10);                /* reset recovery (USB 2.0, 7.1.7.5) */
    return (port_read(x, port) & PORT_ENABLED) != 0;
}

/* --------------------------------------------------------- devices -- */

static uint64_t devices_leaked;         /* slots that wouldn't disable: pages kept */

/* A camera stream's ring and buffers, when its slot was disabled or it
 * never had an endpoint (STREAM PAGES): the controller no longer has
 * them. */
static void stream_free_pages(struct video_stream *s)
{
    ring_free(&s->ring);
    for (size_t i = 0; i < USBV_TDS; i++) {
        if (s->buf[i] != NULL)
            dma_free(s->buf[i], s->buf_phys[i]);
        s->buf[i] = NULL;
    }
    s->pages = s->configured = s->active = s->needs_restart = false;
}

/* Remember a page the controller may still write (see xhci.kept). */
static void keep_page(struct xhci *x, const volatile void *page)
{
    if (page == NULL)
        return;
    x->kept_total++;
    if (x->kept_count < KEPT_LIST_MAX)
        x->kept[x->kept_count++] = (void *)page;
}

/* A device whose slot the controller would not disable - or whose
 * endpoint could not be recovered, or on a controller being reset - may
 * still write its rings, buffers and output context: those pages are
 * kept, never reused (as K19/K67 for a controller; audit 2). The rest is
 * let go. `why` ends the log line. */
static void device_forget_keeping_pages(struct xhci *x, struct usb_device *d, const char *why)
{
    for (size_t i = 0; i < d->hid_count; i++) {
        hid_release_all(&d->hid[i].state);
        keep_page(x, d->hid[i].ring.trbs);
        keep_page(x, d->hid[i].buffer);
    }
    keep_page(x, d->bulk_in.ring.trbs);
    keep_page(x, d->bulk_out.ring.trbs);
    keep_page(x, d->stream.ring.trbs);
    for (size_t i = 0; i < USBV_TDS; i++)
        keep_page(x, d->stream.buf[i]);
    if (d->video != NULL)
        d->video->d = NULL;
    for (size_t i = 0; i < MSC_PAGES; i++)
        keep_page(x, d->pages[i]);
    keep_page(x, d->msc_buf);
    keep_page(x, d->ep0.trbs);
    keep_page(x, d->buf);
    keep_page(x, d->in_ctx);
    keep_page(x, d->out_ctx);
    if (d->storage != NULL) {
        d->storage->d = NULL;
        d->storage->gone = true;
        storage_wake(d->storage);       /* a waiting transfer: CC_GONE */
    }
    __atomic_add_fetch(&devices_leaked, 1, __ATOMIC_RELAXED);
    klog_warn("USB: slot %u %s; its memory is kept, never reused", d->slot, why);
    memset(d, 0, sizeof *d);
}

static void device_free(struct xhci *x, struct usb_device *d)
{
    for (size_t i = 0; i < d->hid_count; i++) {
        hid_release_all(&d->hid[i].state);
        ring_free(&d->hid[i].ring);
        dma_free(d->hid[i].buffer, d->hid[i].buffer_phys);
    }
    ring_free(&d->bulk_in.ring);
    ring_free(&d->bulk_out.ring);
    stream_free_pages(&d->stream);
    if (d->video != NULL)
        d->video->d = NULL;
    for (size_t i = 0; i < MSC_PAGES; i++)
        if (d->pages[i] != NULL)
            dma_free(d->pages[i], d->pages_phys[i]);
    if (d->msc_buf != NULL)
        dma_free(d->msc_buf, d->msc_buf_phys);
    if (d->storage != NULL) {
        /* Its thread finds out, unmounts and frees it. A transfer it waits
         * for (K1190) ends with CC_GONE: the slot was disabled (every
         * endpoint stopped, xHCI 4.6.4) before these pages went back. */
        d->storage->d = NULL;
        d->storage->gone = true;
        storage_wake(d->storage);
    }
    ring_free(&d->ep0);
    dma_free(d->buf, d->buf_phys);
    dma_free(d->in_ctx, d->in_phys);
    if (d->slot != 0 && d->slot <= x->max_slots)
        x->dcbaa[d->slot] = 0;
    dma_free(d->out_ctx, d->out_phys);
    memset(d, 0, sizeof *d);
}

/* bInterval -> the endpoint context's interval (2^n x 125 us). */
static uint32_t ep_interval(uint8_t speed, uint8_t interval)
{
    if (speed == SPEED_FULL || speed == SPEED_LOW) {
        /* bInterval is in milliseconds (8 x 125 us). */
        uint32_t frames = interval == 0 ? 1 : interval, n = 0;
        while ((1u << (n + 1)) <= frames * 8)
            n++;
        return n < 3 ? 3 : n > 10 ? 10 : n;
    }
    uint32_t n = interval == 0 ? 0 : interval - 1u;     /* 2^(bInterval-1) x 125 us */
    return n > 15 ? 15 : n;
}

/* Read the configuration descriptor: note the HID interfaces and their
 * interrupt IN endpoints. Returns the configuration value. */
/*
 * May an endpoint use device context index `dci`? Endpoint number 0 is the
 * control endpoint: its "IN" and "OUT" halves map to index 1 (endpoint 0
 * itself) and 0 (the slot context, not an endpoint at all). A device that
 * names endpoint 0 (or 0x80) as its interrupt or bulk endpoint would make
 * us configure the slot or endpoint 0 as something else. Two interfaces
 * naming the same endpoint would make us set one context up twice. Both
 * are lies a real device never tells: the endpoint is ignored.
 */
static bool dci_usable(const struct usb_device *d, uint8_t dci)
{
    if (dci < 2 || dci > 31)
        return false;
    for (size_t i = 0; i < d->hid_count; i++)
        if (d->hid[i].dci == dci)
            return false;
    return d->bulk_in.dci != dci && d->bulk_out.dci != dci;
}

/* The endpoint context's interval for an isochronous endpoint: bInterval
 * is an exponent at every speed (USB 2.0 table 9-13): 2^(b-1) frames at
 * full speed, microframes above. */
static uint32_t iso_interval(uint8_t speed, uint8_t interval)
{
    uint32_t b = interval == 0 ? 1 : interval > 16 ? 16 : interval;
    uint32_t n = b - 1 + (speed == SPEED_FULL || speed == SPEED_LOW ? 3 : 0);
    return n > 15 ? 15 : n;
}

static uint8_t parse_configuration(struct usb_device *d, const uint8_t *c, size_t length)
{
    uint8_t value = length >= 6 ? c[5] : 1;
    struct hid_endpoint *current = NULL;
    bool in_msc = false;
    struct bulk_endpoint *last_bulk = NULL;
    size_t i = 0;
    while (i + 2 <= length) {
        uint8_t len = c[i], type = c[i + 1];
        if (len < 2 || i + len > length)
            break;
        if (type == 4 && len >= 9) {                    /* interface */
            current = NULL;
            last_bulk = NULL;
            /* A disk: class 8 (mass storage), SCSI commands (6), bulk-only
             * transport (0x50). Alternate setting 0: UAS disks offer the
             * faster "UAS" protocol as setting 1, and bulk-only as 0. */
            in_msc = !d->msc && c[i + 3] == 0 && c[i + 5] == 8 && c[i + 6] == 6 &&
                     c[i + 7] == 0x50;
            if (in_msc) {
                d->msc_interface = c[i + 2];
                memset(&d->bulk_in, 0, sizeof d->bulk_in);
                memset(&d->bulk_out, 0, sizeof d->bulk_out);
            }
            if (c[i + 3] == 0 && c[i + 5] == 3 && d->hid_count < MAX_HID) {
                current = &d->hid[d->hid_count];
                memset(current, 0, sizeof *current);
                current->interface = c[i + 2];
                /* subclass 1 = boot interface; protocol 1 keyboard, 2 mouse */
                current->layout.keyboard = c[i + 6] == 1 && c[i + 7] == 1;
                current->layout.mouse = c[i + 6] == 1 && c[i + 7] == 2;
            }
        } else if (type == 0x21 && len >= 9 && current != NULL) {  /* HID descriptor */
            current->report_length = (uint16_t)(c[i + 7] | c[i + 8] << 8);
        } else if (type == 5 && len >= 7 && in_msc && (c[i + 3] & 3) == 2) {   /* bulk */
            uint8_t address = c[i + 2];
            struct bulk_endpoint *e = (address & 0x80) ? &d->bulk_in : &d->bulk_out;
            uint8_t dci = (uint8_t)((address & 0xF) * 2 + ((address & 0x80) ? 1 : 0));
            if (e->address == 0 && dci_usable(d, dci)) {
                e->address = address;
                e->max_packet = (uint16_t)((c[i + 4] | c[i + 5] << 8) & 0x7FF);
                e->dci = dci;
                last_bulk = e;
            }
            if (d->bulk_in.address != 0 && d->bulk_out.address != 0)
                d->msc = true;
        } else if (type == 0x30 && len >= 6 && last_bulk != NULL) {   /* SuperSpeed companion */
            last_bulk->max_burst = c[i + 2] > 15 ? 15 : c[i + 2];
            last_bulk = NULL;
        } else if (type == 5 && len >= 7 && current != NULL && current->address == 0) {
            uint8_t address = c[i + 2], attributes = c[i + 3];
            uint8_t dci = (uint8_t)((address & 0xF) * 2 + 1);
            if ((address & 0x80) && (attributes & 3) == 3 &&       /* interrupt IN */
                dci_usable(d, dci)) {
                current->address = address;
                current->max_packet = (uint16_t)((c[i + 4] | c[i + 5] << 8) & 0x7FF);
                current->interval = c[i + 6];
                current->dci = dci;
                d->hid_count++;
                current = NULL;
            }
        }
        i += len;
    }
    return value;
}

static const char *speed_name(uint8_t speed)
{
    switch (speed) {
    case SPEED_LOW:   return "low speed";
    case SPEED_FULL:  return "full speed";
    case SPEED_HIGH:  return "high speed";
    case SPEED_SUPER: return "SuperSpeed";
    default:          return "SuperSpeed+";
    }
}

/* Set up one HID interface: boot protocol, or parse its descriptor. */
static bool setup_hid(struct xhci *x, struct usb_device *d, struct hid_endpoint *e)
{
    bool boot_keyboard = e->layout.keyboard, boot_mouse = e->layout.mouse;
    /* "usbhid=report" (boot option): always parse the descriptors - to
     * test that path, or if a device's boot format misbehaves. */
    if ((boot_keyboard || boot_mouse) && !boot_cmdline_has("usbhid=report")) {
        /* SET_PROTOCOL(boot): a fixed report format, no parsing needed. */
        if (control(x, d, 0x21, 0x0B, 0, e->interface, 0) == CC_SUCCESS) {
            if (boot_keyboard)
                hid_boot_keyboard(&e->layout);
            else
                hid_boot_mouse(&e->layout);
            control(x, d, 0x21, 0x0A, 0, e->interface, 0);  /* SET_IDLE: only on change */
            return true;
        }
    }
    /* Report protocol: read and parse the report descriptor. */
    uint16_t length = e->report_length;
    if (length == 0 || length > PAGE_SIZE)
        length = PAGE_SIZE;
    if (get_descriptor(x, d, 0x22, 0, e->interface, length) != CC_SUCCESS)
        return false;
    if (!hid_parse(d->buf, length, &e->layout))
        return false;
    control(x, d, 0x21, 0x0A, 0, e->interface, 0);
    return true;
}

/* ------------------------------------------------------ USB disks -- */

/*
 * DISKS WAIT WITHOUT THE LOCK (K1190, audit 10 drivers)
 * A disk's transfer may take up to bulk_timeout_ms (20 s: a hard disk
 * spinning up, a slow stick). Before K1190 its thread held the
 * controller's lock all that time, so a stalled disk held up everything
 * else on the controller: a keyboard's recovery, a camera, the port scan
 * (a plug or unplug), the other disks. Now the lock is held only to queue
 * the transfer (ring and doorbell) and to read its result:
 *  - bulk() notes the transfer in its usb_storage (waiting, its TRBs) and
 *    lets the lock go. Whoever reads the event ring - always under the
 *    lock: the controller's thread, any command's or control transfer's
 *    wait, or the disk's own thread - hands the transfer's event over
 *    (handle_event -> storage_event) and ups the disk's semaphore.
 *  - The disk's thread meanwhile reads the event ring itself whenever the
 *    lock is free (mutex_trylock: a thread waiting for the lock gets it
 *    first, the mutex's hand-off rule), so a transfer that ends in
 *    microseconds costs no more than before - most do - and a controller
 *    without interrupts needs no other thread to look. After a short spin
 *    it sleeps on its semaphore, 1 ms (polled) or 5 ms (interrupts) at a
 *    time, and checks the controller's health as wait_event does.
 *  - The device may be unplugged, broken (by the composite device's other
 *    function) or forgotten (a controller reset) meanwhile; each of those
 *    wakes the thread (storage_wake), and it finds out under the lock: a
 *    forgotten device is never touched again (CC_GONE - its slot was
 *    disabled before its pages went back, or the pages were kept), a
 *    broken one or a failed controller ends the transfer (CC_BROKEN).
 *  - One transfer per disk at a time (one thread per disk, one SCSI
 *    command at a time), so one waiting slot per usb_storage does; two
 *    disks on one controller now wait side by side.
 * What still runs under the lock: the recovery after an error or a time-
 * out (Stop or Reset Endpoint, Set TR Dequeue Pointer, a Bulk-Only Mass
 * Storage Reset's control transfers) - commands every user of the
 * controller shares, each with its own time limit (K1300).
 */

/* The disk's transfer is over, one way or another. Lock held. */
static bool storage_wait_over(struct xhci *x, struct usb_device *d, struct usb_storage *s)
{
    return s->done || s->d != d || d->broken || x->failed || x->gone;
}

/* Wait for the transfer bulk() queued (DISKS WAIT WITHOUT THE LOCK),
 * until storage_wait_over or `deadline`. Called and returns with `lock`
 * held; does not hold it while it waits. */
static void storage_wait(struct xhci *x, struct usb_device *d, struct usb_storage *s,
                         uint64_t deadline)
{
    uint32_t nap = x->irq ? 5 : 1;
    uint32_t spins = 0;
    bool woken = false;
    s->empty_wakes = 0;
    mutex_unlock(&x->lock);
    for (;;) {
        if (mutex_trylock(&x->lock)) {
            struct trb ev;
            while (!storage_wait_over(x, d, s) && next_event(x, &ev))
                handle_event(x, &ev);
            if (storage_wait_over(x, d, s) || timer_ticks() >= deadline)
                return;
            if (woken)
                s->empty_wakes++;       /* a stale up: none expected */
            woken = false;
            /* About to sleep: is the controller still well? (As in
             * wait_event: once per sleep, a register read is a round trip
             * over PCIe.) A failed one is reset by its thread. */
            if (spins >= 20000 && !controller_check(x))
                return;
            nap = x->irq ? 5 : 1;
            mutex_unlock(&x->lock);
        } else if (timer_ticks() >= deadline) {
            mutex_lock(&x->lock);
            return;
        }
        if (spins < 20000) {
            spins++;
            cpu_relax();
            continue;
        }
        if (semaphore_down_timeout(&s->wake, nap) == 0)
            woken = true;
    }
}

/*
 * One bulk transfer of `length` bytes, in pages (a TRB each, chained into
 * one "TD"). Returns the completion code (a short transfer counts as
 * success) and the bytes moved. On a STALL the endpoint is reset, here
 * and on the device. Called with `lock` held and returns with it held,
 * but lets it go while the device answers (DISKS WAIT WITHOUT THE LOCK):
 * on CC_GONE the device was forgotten meanwhile and `d` must not be
 * touched again (it may already be another device).
 */
static uint32_t bulk(struct xhci *x, struct usb_device *d, struct bulk_endpoint *e,
                     const phys_addr_t *pages, uint32_t length, uint32_t *actual)
{
    uint32_t count = (length + PAGE_SIZE - 1) / PAGE_SIZE;
    struct usb_storage *s = d->storage;
    *actual = 0;
    if (count == 0 || count > MSC_PAGES)
        return CC_TIMEOUT;
    if (d->broken || x->failed || s == NULL)
        return CC_BROKEN;
    ring_reserve(&e->ring, count);
    uint32_t mps = e->max_packet ? e->max_packet : 512;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t piece = length - i * PAGE_SIZE < PAGE_SIZE ? length - i * PAGE_SIZE : PAGE_SIZE;
        /* "TD size": how many packets are still to come after this TRB. */
        uint32_t rest = length - i * PAGE_SIZE - piece, packets = (rest + mps - 1) / mps;
        uint32_t status = piece | (packets > 31 ? 31 : packets) << 17;
        uint32_t control = TRB_TYPE(TRB_NORMAL) | TRB_SHORT_OK |
                           (i + 1 == count ? TRB_IOC : TRB_CHAIN);
        s->wait_at[i] = ring_push(&e->ring, pages[i], status, control);
    }
    s->wait_count = count;
    s->wait_dci = e->dci;
    s->done = false;
    while (semaphore_trydown(&s->wake))
        ;                               /* earlier transfers' ups (F1) */
    s->waiting = true;
    doorbell(x, d->slot, e->dci);

    storage_wait(x, d, s, timer_deadline_ms(x->bulk_timeout_ms));
    s->waiting = false;
    if (s->d != d)
        return CC_GONE;                 /* forgotten: d is not ours now */
    struct trb ev;
    if (!s->done) {
        if (d->broken || x->failed || x->gone)
            return CC_BROKEN;
        /* Timed out: not left queued (a late answer would land in pages
         * the next transfer uses). */
        if (recover_endpoint(x, d, e->dci, &e->ring))
            while (wait_event(x, TRB_EV_TRANSFER, d->slot, e->dci, 0, &ev, 5))
                ;
        return CC_TIMEOUT;
    }
    ev = s->event;
    uint32_t code = ev.status >> 24;
    uint32_t residual = ev.status & 0xFFFFFF;
    uint32_t index = count - 1;
    bool ours = false;
    for (uint32_t i = 0; i < count; i++)
        if (s->wait_at[i] == ev.param) {
            index = i;
            ours = true;
        }
    uint32_t piece = length - index * PAGE_SIZE < PAGE_SIZE ? length - index * PAGE_SIZE : PAGE_SIZE;
    *actual = !ours ? 0 : index * PAGE_SIZE + (residual <= piece ? piece - residual : 0);
    if (code == CC_SHORT && index + 1 != count) {
        /* Stopped early: the last TRB may still report. */
        while (wait_event(x, TRB_EV_TRANSFER, d->slot, e->dci, 0, &ev, 2))
            ;
    }
    if (code == CC_SUCCESS || code == CC_SHORT) {
        ring_settled(&e->ring);
        power_activity_io(HWINFO_ACT_USB_TRANSFERS, HWINFO_ACT_USB_BYTES, *actual);
        return CC_SUCCESS;
    }
    if (recover_endpoint(x, d, e->dci, &e->ring) && code == CC_STALL)
        control(x, d, 0x02, 1, 0, e->address, 0);   /* CLEAR_FEATURE(ENDPOINT_HALT) */
    return code;
}

/* After a protocol error: "Bulk-Only Mass Storage Reset", then un-halt
 * both endpoints (USB MSC bulk-only spec, 5.3.4). */
static void reset_recovery(struct xhci *x, struct usb_device *d)
{
    control(x, d, 0x21, 0xFF, 0, d->msc_interface, 0);
    control(x, d, 0x02, 1, 0, d->bulk_in.address, 0);
    control(x, d, 0x02, 1, 0, d->bulk_out.address, 0);
    recover_endpoint(x, d, d->bulk_in.dci, &d->bulk_in.ring);
    recover_endpoint(x, d, d->bulk_out.dci, &d->bulk_out.ring);
}

#define CBW_SIGNATURE   0x43425355u     /* "USBC" */
#define CSW_SIGNATURE   0x53425355u     /* "USBS" */
#define CSW_OFFSET      64              /* in d->msc_buf; the CBW is at 0 */

/*
 * Bulk-only transport: a 31-byte "command block wrapper" (CBW) holding
 * the SCSI command goes OUT, the data goes IN or OUT, and a 13-byte
 * "command status wrapper" (CSW) comes IN: passed, failed, or "phase
 * error" (we disagreed about the data).
 */
static uint64_t storage_commands;       /* SCSI commands sent (atomic)    */

static int storage_command(void *context, const uint8_t *cdb, uint8_t cdb_length, bool in,
                           void *data, uint32_t length, uint32_t *actual)
{
    struct usb_storage *s = context;
    struct xhci *x = s->x;
    *actual = 0;
    if (length > MSC_PAGES * PAGE_SIZE || cdb_length > 16)
        return -EIO;
    __atomic_add_fetch(&storage_commands, 1, __ATOMIC_RELAXED);
    /* The whole command, CBW to CSW, alone on this disk (K1380). */
    mutex_lock(&s->command_lock);
    mutex_lock(&x->lock);
    struct usb_device *d = s->d;
    if (d == NULL || d->broken) {
        mutex_unlock(&x->lock);
        mutex_unlock(&s->command_lock);
        return -ENODEV;
    }
    uint32_t tag = ++s->tag;
    uint8_t *cbw = d->msc_buf;
    memset(cbw, 0, 31);
    uint32_t signature = CBW_SIGNATURE;
    memcpy(cbw, &signature, 4);
    memcpy(cbw + 4, &tag, 4);
    memcpy(cbw + 8, &length, 4);
    cbw[12] = in ? 0x80 : 0;
    cbw[13] = 0;                                /* LUN 0 */
    cbw[14] = cdb_length;
    memcpy(cbw + 15, cdb, cdb_length);

    /* Each bulk() lets the lock go while the disk answers (K1190): after
     * CC_GONE the device was forgotten meanwhile, and d is not touched. */
    int result = -EIO;
    uint32_t moved = 0, got;
    uint32_t code = bulk(x, d, &d->bulk_out, &d->msc_buf_phys, 31, &got);
    if (code == CC_GONE)
        goto gone;
    if (code != CC_SUCCESS)
        goto reset;
    if (length > 0) {
        if (!in)
            for (uint32_t i = 0; i * PAGE_SIZE < length; i++)
                memcpy(d->pages[i], (const uint8_t *)data + i * PAGE_SIZE,
                       length - i * PAGE_SIZE < PAGE_SIZE ? length - i * PAGE_SIZE : PAGE_SIZE);
        code = bulk(x, d, in ? &d->bulk_in : &d->bulk_out, d->pages_phys, length, &moved);
        if (code == CC_GONE)
            goto gone;
        if (code != CC_SUCCESS && code != CC_STALL)
            goto reset;                         /* a STALL: the CSW says why */
    }
    phys_addr_t csw_phys = d->msc_buf_phys + CSW_OFFSET;
    code = bulk(x, d, &d->bulk_in, &csw_phys, 13, &got);
    if (code == CC_STALL)
        code = bulk(x, d, &d->bulk_in, &csw_phys, 13, &got);
    if (code == CC_GONE)
        goto gone;
    const uint8_t *csw = d->msc_buf + CSW_OFFSET;
    uint32_t csw_signature, csw_tag;
    memcpy(&csw_signature, csw, 4);
    memcpy(&csw_tag, csw + 4, 4);
    if (code != CC_SUCCESS || got != 13 || csw_signature != CSW_SIGNATURE || csw_tag != tag ||
        csw[12] > 1)
        goto reset;                             /* incl. status 2, "phase error" */
    result = csw[12];                           /* 0 passed, 1 failed */
    if (in)
        for (uint32_t i = 0; i * PAGE_SIZE < moved; i++)
            memcpy((uint8_t *)data + i * PAGE_SIZE, d->pages[i],
                   moved - i * PAGE_SIZE < PAGE_SIZE ? moved - i * PAGE_SIZE : PAGE_SIZE);
    *actual = moved;
    mutex_unlock(&x->lock);
    mutex_unlock(&s->command_lock);
    return result;

reset:
    reset_recovery(x, d);
    /* A device whose endpoints could not be recovered, or on a controller
     * that failed: as if unplugged (s->gone is set; msc.c unmounts). */
    bool lost = d->broken || x->failed;
    mutex_unlock(&x->lock);
    mutex_unlock(&s->command_lock);
    return lost ? -ENODEV : -EIO;

gone:
    mutex_unlock(&x->lock);
    mutex_unlock(&s->command_lock);
    return -ENODEV;
}

static int storage_thread(void *argument)
{
    struct usb_storage *s = argument;
    msc_run(&s->transport);
    /* Done: unplugged and forgotten, or not a usable disk (then the device
     * stays attached, unused). */
    mutex_lock(&s->x->lock);
    if (s->d != NULL)
        s->d->storage = NULL;
    mutex_unlock(&s->x->lock);
    kfree(s);
    return 0;
}

/* Hand a configured disk to a thread of its own (msc.c). */
static void start_storage(struct xhci *x, struct usb_device *d)
{
    struct usb_storage *s = kzalloc(sizeof *s);
    if (s == NULL)
        return;
    s->x = x;
    s->d = d;
    semaphore_init(&s->wake, 0, "usb disk");
    mutex_init(&s->command_lock, "usb disk command");
    s->transport = (struct msc_transport){
        .command = storage_command, .context = s, .max_transfer = MSC_PAGES * PAGE_SIZE,
        .gone = &s->gone, .vendor = d->vendor, .product = d->product,
    };
    s->transport.serial = d->serial;
    /* Found at boot: named in root-port order (K1425) - the controller's
     * PCI address, then the port, announced before its thread runs. */
    if (x->boot_scan && x->pci != NULL) {
        uint32_t order = (uint32_t)x->pci->bus << 16 | (uint32_t)(x->pci->slot & 31) << 11 |
                         (uint32_t)(x->pci->function & 7) << 8 | d->port;
        if (msc_boot_expect(order))
            s->transport.boot_order = order;
    }
    d->storage = s;
    struct thread *t = thread_create("usb-disk", storage_thread, s);
    if (t == NULL) {
        msc_boot_done(s->transport.boot_order);
        d->storage = NULL;
        kfree(s);
        return;
    }
    thread_detach(t);
}

/* Set up a bulk endpoint's context (in the input context). */
static bool setup_bulk(struct xhci *x, struct usb_device *d, struct bulk_endpoint *e)
{
    if (!ring_init(x, &e->ring))
        return false;
    uint16_t mps = e->max_packet;
    if (mps == 0)
        mps = d->speed >= SPEED_SUPER ? 1024 : d->speed == SPEED_HIGH ? 512 : 64;
    e->max_packet = mps;
    uint32_t type = (e->address & 0x80) ? 6 : 2;         /* bulk IN / bulk OUT */
    volatile uint32_t *ep = in_ctx(x, d, 1u + e->dci);
    ep[0] = 0;
    ep[1] = 3u << 1 | type << 3 | (uint32_t)e->max_burst << 8 | (uint32_t)mps << 16;
    ep[2] = (uint32_t)e->ring.phys | 1;
    ep[3] = (uint32_t)(e->ring.phys >> 32);
    ep[4] = 3072;                                       /* average TRB length */
    return true;
}

/* ------------------------------------------------------- cameras -- */

/* A stream's ring as at its first use: empty, our cycle 1, the link
 * TRB not ours yet. Only once its endpoint was dropped (STREAM PAGES). */
static void ring_reset(struct ring *r)
{
    memset((void *)r->trbs, 0, PAGE_SIZE);
    r->enqueue = 0;
    r->cycle = 1;
    r->pending = 0;
    volatile struct trb *link = &r->trbs[RING_TRBS - 1];
    link->param = r->phys;
    link->status = 0;
    link->control = TRB_TYPE(TRB_LINK) | TRB_TOGGLE;
}

/* The stream's pages: allocated at the camera's first start, reused after
 * (STREAM PAGES). False: no memory (what was allocated stays, for the
 * next try or the slot's end). */
static bool stream_pages(struct xhci *x, struct video_stream *s)
{
    if (s->pages) {
        ring_reset(&s->ring);
        return true;
    }
    if (s->ring.trbs == NULL && !ring_init(x, &s->ring))
        return false;
    for (size_t i = 0; i < USBV_TDS; i++)
        if (s->buf[i] == NULL && (s->buf[i] = dma_page(x, &s->buf_phys[i])) == NULL)
            return false;
    s->pages = true;
    return true;
}

/* Start a camera's stream (usbv_stream_start). Lock held. */
static int video_start(struct xhci *x, struct usbv *v, const struct usbv_stream_params *p,
                       const struct usbv_sink *sink)
{
    struct usb_device *d = v->d;
    if (d == NULL || d->broken || x->failed || x->gone)
        return -ENODEV;
    struct video_stream *s = &d->stream;
    if (s->configured)
        return -EBUSY;
    if (sink == NULL || sink->payload == NULL || sink->lost == NULL || sink->failed == NULL)
        return -EINVAL;
    uint8_t dci = (uint8_t)((p->ep_address & 0xF) * 2 + 1);
    uint32_t mps = p->max_packet & 0x7FF;
    if (!(p->ep_address & 0x80) || (p->ep_address & 0xF) == 0 || !dci_usable(d, dci) ||
        mps == 0 || p->bytes_per_interval == 0)
        return -EINVAL;
    if (p->bytes_per_interval > PAGE_SIZE)
        return -ENOSYS;                        /* PLAN.md K692 */
    /* The pages (kept with the device) survive; the rest starts afresh. */
    s->active = s->needs_restart = false;
    s->restarts = 0;
    s->restart_window_ms = 0;
    s->interface = p->interface;
    s->address = p->ep_address;
    s->dci = dci;
    s->td_bytes = p->bytes_per_interval;
    s->packets = (s->td_bytes + mps - 1) / mps;
    s->burst = d->speed >= SPEED_SUPER ? p->ss_burst : 0;
    s->head = s->queued = 0;
    s->errors = s->good = 0;
    s->ever_good = false;
    s->variant = d->video_variant;
    s->error_window_ms = 0;
    memset(&s->sink, 0, sizeof s->sink);
    if (!stream_pages(x, s))
        return -ENOMEM;
    /* SET_INTERFACE: the alternate setting that has the endpoint. */
    uint32_t code = control(x, d, 0x01, 11, p->alt, p->interface, 0);
    if (code != CC_SUCCESS) {
        klog_warn("USB camera %04x:%04x: it refused alternate setting %u (code %u: %s)",
                  d->vendor, d->product, p->alt, code, cc_words(code));
        return d->broken || x->failed ? -ENODEV : -EIO;
    }
    /* The endpoint context (xHCI 6.2.3): isochronous IN, no retries. */
    uint32_t max_burst = d->speed >= SPEED_SUPER ? p->ss_burst
                       : d->speed == SPEED_HIGH ? (p->max_packet >> 11) & 3 : 0;
    if (max_burst == 3 && d->speed == SPEED_HIGH)
        max_burst = 0;                          /* reserved: one transaction */
    uint32_t mult = d->speed >= SPEED_SUPER ? p->ss_mult & 3 : 0;
    uint32_t esit = s->td_bytes;
    volatile uint32_t *ep = in_ctx(x, d, 1u + dci);
    ep[0] = mult << 8 | iso_interval(d->speed, p->interval) << 16 | (esit >> 16) << 24;
    ep[1] = 0u << 1 | 5u << 3 | max_burst << 8 | mps << 16;
    ep[2] = (uint32_t)s->ring.phys | 1;
    ep[3] = (uint32_t)(s->ring.phys >> 32);
    ep[4] = s->td_bytes | (esit & 0xFFFF) << 16;
    uint32_t last = dci > d->last_dci ? dci : d->last_dci;
    in_ctx(x, d, 0)[0] = 0;
    in_ctx(x, d, 0)[1] = 1u | 1u << dci;
    in_ctx(x, d, 1)[0] = (uint32_t)d->speed << 20 | last << 27;
    code = command(x, d->in_phys, TRB_TYPE(TRB_CONFIGURE_ENDPOINT) | (uint32_t)d->slot << 24,
                   NULL);
    if (code != CC_SUCCESS) {
        klog_warn("USB camera %04x:%04x: its endpoint was not configured (code %u: %s)",
                  d->vendor, d->product, code,
                  code == CC_BANDWIDTH ? "no bus time left for it" : cc_words(code));
        if (code == CC_TIMEOUT)
            /* Aborted unanswered: it may have been done all the same, the
             * endpoint holding our ring. Never used or freed again. */
            device_broken(d, dci, "configuring the camera's endpoint", code);
        else
            (void)control(x, d, 0x01, 11, 0, p->interface, 0);
        return code == CC_BANDWIDTH ? -EBUSY : d->broken || x->failed ? -ENODEV : -EIO;
    }
    d->last_dci = (uint8_t)last;
    /* The counters start again only now: a start that failed keeps the
     * last stream's evidence for the report (review, 24 December 2026). */
    uint64_t streams = v->stats.streams;
    memset(&v->stats, 0, sizeof v->stats);
    v->stats.streams = streams + 1;
    v->stats.variant = s->variant;
    s->configured = true;
    s->sink = *sink;
    video_queue_all(x, d);
    return 0;
}

/*
 * Make sure the stream's endpoint is not running (STOPPING, step 1):
 * Stop Endpoint until its context says Stopped, Halted or Error - a
 * Context State Error is believed only when the state agrees. False when
 * it can't be had (the caller breaks the device: its pages are kept).
 */
static bool video_endpoint_quiet(struct xhci *x, struct usb_device *d)
{
    struct video_stream *s = &d->stream;
    uint32_t target = (uint32_t)s->dci << 16 | (uint32_t)d->slot << 24;
    for (uint32_t tries = 0; tries < VIDEO_STOP_TRIES; tries++) {
        if (endpoint_state(x, d, s->dci) != EP_RUNNING)
            return true;
        uint32_t code = command(x, 0, TRB_TYPE(TRB_STOP_ENDPOINT) | target, NULL);
        if (code != CC_SUCCESS && code != CC_CONTEXT_STATE) {
            device_broken(d, s->dci, "stopping the camera's stream", code);
            return false;
        }
        if (code == CC_CONTEXT_STATE && endpoint_state(x, d, s->dci) == EP_RUNNING)
            video_stats(d)->stop_retries++;     /* Linux's "ctx is running": again */
    }
    if (endpoint_state(x, d, s->dci) != EP_RUNNING)
        return true;
    device_broken(d, s->dci, "stopping the camera's stream (it still ran after every Stop)",
                  CC_CONTEXT_STATE);
    return false;
}

/*
 * The endpoint halted or went to its Error state (video_event): start it
 * again - Reset Endpoint if halted, the ring moved past every transfer
 * (recover_endpoint), all of them queued afresh. At most
 * VIDEO_RESTARTS_MAX in VIDEO_RESTART_WINDOW_MS, then the stream is given
 * up. Lock held; from the controller's thread only (commands).
 */
static void recover_video(struct xhci *x)
{
    for (size_t k = 0; k < MAX_DEVICES && !x->failed; k++) {
        struct usb_device *d = &x->devices[k];
        struct video_stream *s = &d->stream;
        if (!d->used || d->broken || !s->configured)
            continue;
        /* The progress check (review, 24 December 2026): the controller
         * may write a halted endpoint's state back after its event was
         * read, and a halted endpoint ignores doorbells - its picture
         * would just stop. A stream with no event for VIDEO_SILENT_MS
         * whose endpoint now reads Halted or Error is started again. */
        if (s->active && !s->needs_restart &&
            timer_uptime_ms() - s->last_event_ms >= VIDEO_SILENT_MS) {
            uint32_t state = endpoint_state(x, d, s->dci);
            if (state == EP_HALTED || state == EP_ERROR) {
                video_stats(d)->silent_halts++;
                video_needs_restart(x, d, 0);
            }
        }
        if (!s->needs_restart)
            continue;
        s->needs_restart = false;
        struct usbv_stats *st = video_stats(d);
        uint64_t now = timer_uptime_ms();
        if (s->restarts == 0 || now - s->restart_window_ms >= VIDEO_RESTART_WINDOW_MS) {
            s->restart_window_ms = now;
            s->restarts = 0;
        }
        if (++s->restarts > VIDEO_RESTARTS_MAX) {
            char why[72];
            ksnprintf(why, sizeof why, "the stream's endpoint failed %u times in %u s (code %u)",
                      s->restarts, VIDEO_RESTART_WINDOW_MS / 1000, s->restart_code);
            video_give_up(d, why, s->restart_code == CC_TRB_ERROR && !s->ever_good);
            continue;
        }
        uint32_t state = endpoint_state(x, d, s->dci);
        if (!recover_endpoint(x, d, s->dci, &s->ring))
            continue;                   /* broken: retire_broken lets it go */
        st->restarts++;
        klog_warn("USB camera %04x:%04x: its stream's endpoint stopped (code %u: %s; state %u); "
                  "started again (%u of %u in %u s)", d->vendor, d->product, s->restart_code,
                  s->restart_code == 0 ? "found halted with no event" : cc_words(s->restart_code),
                  state, s->restarts, VIDEO_RESTARTS_MAX,
                  VIDEO_RESTART_WINDOW_MS / 1000);
        if (s->restart_code == CC_TRB_ERROR && st->have_bad_trb && st->trb_errors == 1) {
            klog_warn("USB camera %04x:%04x: the TRB it refused (ring slot %u; address as "
                      "its page offset): %03x %08x %08x", d->vendor, d->product, st->bad_slot,
                      st->bad_trb[0], st->bad_trb[2], st->bad_trb[3]);
            klog_warn("USB camera %04x:%04x: the error event %08x %08x; the endpoint's "
                      "context as the controller holds it %08x %08x %08x", d->vendor,
                      d->product, st->bad_event[0], st->bad_event[1], st->bad_ep_ctx[0],
                      st->bad_ep_ctx[1], st->bad_ep_ctx[2]);
        }
        /* VIDEO FORMS: refused before any transfer came back - the next
         * form, kept for the device if it works. */
        if (s->restart_code == CC_TRB_ERROR && !s->ever_good &&
            d->video_variant + 1u < VIDEO_FORMS) {
            d->video_variant++;
            s->variant = d->video_variant;
            st->variant = s->variant;
            klog_warn("USB camera %04x:%04x: its first transfer was refused: trying the "
                      "Isoch TRB form %u (%s)", d->vendor, d->product, s->variant,
                      s->variant == 1 ? "no BEI" : "no BEI, no ISP");
        }
        video_queue_all(x, d);
    }
}

/* SET_INTERFACE(0) at a stop (STOPPING, step 3): tried twice. */
static void video_alt_zero(struct xhci *x, struct usb_device *d)
{
    struct usbv_stats *st = video_stats(d);
    uint32_t code = CC_BROKEN;
    for (int tries = 0; tries < 2 && !d->broken && !x->failed; tries++) {
        code = control(x, d, 0x01, 11, 0, d->stream.interface, 0);
        if (code == CC_SUCCESS)
            return;
    }
    st->alt0_failures++;
    st->alt0_code = code;
    if (d->broken || x->failed)
        return;
    /* K716: it may still be streaming to nobody, its light on, and only
     * a reset tells it otherwise. Its endpoint is dropped, so nothing of
     * ours is at risk: it is retired (retire_broken turns its USB 2 port
     * off: no more SOFs, it suspends and the light goes off), then
     * attached again from the next port scan - the port reset puts every
     * interface back to setting 0 (USB 2.0 section 9.1.1.3) - so a
     * built-in webcam comes back without a replug. */
    klog_warn("USB camera %04x:%04x: it refused alternate setting 0 (code %u: %s); its "
              "endpoint is dropped already; its port is turned off and reset so its light "
              "goes off, and it is attached again", d->vendor, d->product, code,
              cc_words(code));
    d->broken = true;
    d->reset_port = true;
}

/* Stop it (usbv_stream_stop, STOPPING). Lock held. */
static void video_stop(struct xhci *x, struct usbv *v)
{
    struct usb_device *d = v->d;
    if (d == NULL || !d->stream.configured)
        return;
    struct video_stream *s = &d->stream;
    s->active = false;                          /* events of it are ignored now */
    s->needs_restart = false;
    memset(&s->sink, 0, sizeof s->sink);
    if (d->broken || x->failed)
        return;                                 /* its pages stay with the device */
    if (!video_endpoint_quiet(x, d))
        return;                                 /* broken: pages kept for good */
    in_ctx(x, d, 0)[0] = 1u << s->dci;          /* drop it */
    in_ctx(x, d, 0)[1] = 1u;
    in_ctx(x, d, 1)[0] = (uint32_t)d->speed << 20 | (uint32_t)d->last_dci << 27;
    uint32_t code = command(x, d->in_phys,
                            TRB_TYPE(TRB_CONFIGURE_ENDPOINT) | (uint32_t)d->slot << 24, NULL);
    if (code != CC_SUCCESS) {
        device_broken(d, s->dci, "dropping the camera's endpoint", code);
        return;
    }
    s->configured = false;                      /* the pages stay (STREAM PAGES) */
    /* Setting 0: the camera stops sending; its light goes off. */
    video_alt_zero(x, d);
}

void usbv_stream_stats(struct usbv *v, struct usbv_stats *out)
{
    mutex_lock(&v->x->lock);
    *out = v->stats;
    mutex_unlock(&v->x->lock);
}

int usbv_control(struct usbv *v, uint8_t type, uint8_t request, uint16_t value,
                 uint16_t index, void *data, uint16_t length)
{
    if (length > PAGE_SIZE || (length != 0 && data == NULL))
        return -EINVAL;
    struct xhci *x = v->x;
    mutex_lock(&x->lock);
    struct usb_device *d = v->d;
    int err;
    if (d == NULL || d->broken || x->failed || x->gone) {
        err = -ENODEV;
    } else {
        bool in = (type & 0x80) != 0;
        memset(d->buf, 0, length);
        if (!in && length != 0)
            memcpy(d->buf, data, length);
        uint32_t code = control(x, d, type, request, value, index, length);
        if (code == CC_SUCCESS) {
            if (in && length != 0)
                memcpy(data, d->buf, length);
            err = 0;
        } else {
            err = code == CC_STALL ? -EPIPE : d->broken || x->failed ? -ENODEV : -EIO;
        }
    }
    mutex_unlock(&x->lock);
    return err;
}

int usbv_stream_start(struct usbv *v, const struct usbv_stream_params *p,
                      const struct usbv_sink *sink)
{
    mutex_lock(&v->x->lock);
    int err = video_start(v->x, v, p, sink);
    mutex_unlock(&v->x->lock);
    return err;
}

void usbv_stream_stop(struct usbv *v)
{
    mutex_lock(&v->x->lock);
    video_stop(v->x, v);
    mutex_unlock(&v->x->lock);
}

uint8_t usbv_speed(const struct usbv *v)
{
    return v->speed;
}

void usbv_release(struct usbv *v)
{
    kfree(v);
}

size_t xhci_dma_window(uint64_t phys, size_t room, size_t want)
{
    if (want == 0 || want > room || want > 0x10000)
        return SIZE_MAX;
    uint64_t next = (phys | 0xFFFFull) + 1;     /* the first boundary after phys */
    if (phys + want <= next)
        return 0;                               /* from the start */
    if (next - phys <= room - want && ((next + want - 1) >> 16) == (next >> 16))
        return (size_t)(next - phys);           /* from the boundary */
    return SIZE_MAX;
}

/* Read the whole configuration descriptor (`total` bytes) into memory of
 * its own, for a camera (CAMERAS). NULL if it can't be had. */
static uint8_t *read_config(struct xhci *x, struct usb_device *d, uint16_t total,
                            size_t *length)
{
    size_t want = total > USBV_CONFIG_MAX ? USBV_CONFIG_MAX : total;
    uint8_t *copy = kmalloc(want);
    if (copy == NULL)
        return NULL;
    if (want <= PAGE_SIZE) {
        memcpy(copy, d->buf, want);             /* read already */
    } else {
        /* One Data TRB must not cross a 64 KiB boundary (xHCI 1.2 sections
         * 4.11.7.1 and 6.4.1), and the page allocator gives any run of
         * pages. Twice the room is taken: a run of 2n pages crosses at
         * most one boundary (2n <= 8 pages < 64 KiB), so one side of it
         * holds n whole pages that cross none (xhci_dma_window). */
        size_t room = 2 * ALIGN_UP(want, PAGE_SIZE);
        phys_addr_t phys;
        void *big = dma_alloc_coherent(x->pci, room, x->addr64 ? 0 : DMA_32BIT, &phys);
        size_t at = big == NULL ? 0 : xhci_dma_window(phys, room, want);
        uint32_t code = big == NULL || at == SIZE_MAX ? CC_BROKEN
                      : control_into(x, d, 0x80, 6, 2u << 8, 0, (uint16_t)want, phys + at);
        if (code == CC_SUCCESS)
            memcpy(copy, (uint8_t *)big + at, want);
        /* A device broken meanwhile may still write it: then it is never
         * freed (and not listed in x->kept, which holds single pages). */
        if (big != NULL && !d->broken)
            dma_free_coherent(big, room);
        if (code != CC_SUCCESS) {
            kfree(copy);
            return NULL;
        }
    }
    *length = want;
    return copy;
}

/* Hand a configured camera to uvc.c. Lock held. */
static void start_video(struct xhci *x, struct usb_device *d, uint8_t *config, size_t length)
{
    struct usbv *v = kzalloc(sizeof *v);
    if (v == NULL) {
        kfree(config);
        klog_warn("USB camera %04x:%04x: no memory to keep it", d->vendor, d->product);
        return;
    }
    v->x = x;
    v->d = d;
    v->speed = d->speed;
    d->video = v;
    d->camera = uvc_attach(v, config, length, d->speed, d->vendor, d->product, d->port);
    if (d->camera == NULL) {
        d->video = NULL;
        kfree(v);
        kfree(config);
        return;
    }
    char id[16];
    ksnprintf(id, sizeof id, "%04x:%04x", d->vendor, d->product);
    driver_attach(DRIVER_USB_VIDEO, id);
}

/* A camera's device goes (unplugged, broken, its controller reset): its
 * stream is told, uvc.c lets go. Lock held; before the device's pages
 * are freed or kept. */
static void video_gone(struct usb_device *d, bool broken)
{
    if (d->camera == NULL)
        return;
    d->stream.active = false;
    d->stream.needs_restart = false;
    memset(&d->stream.sink, 0, sizeof d->stream.sink);
    struct uvc_camera *c = d->camera;
    d->camera = NULL;
    if (d->video != NULL)
        d->video->d = NULL;
    d->video = NULL;
    char id[16];
    ksnprintf(id, sizeof id, "%04x:%04x", d->vendor, d->product);
    driver_detach(DRIVER_USB_VIDEO, id);
    uvc_detach(c, broken);
}

/* A string descriptor (USB 2.0, 9.6.7: bLength, type 3, UTF-16LE code
 * units). Its length byte is the device's claim: bounded by what was
 * asked, and by where its reply really ended - the buffer was zeroed
 * first, and no string holds a 0 unit, so the first one is the end of
 * what came (control() does not report the bytes received). */
int xhci_string_units(const uint8_t *desc, size_t got)
{
    if (got < 2 || desc[1] != 3 || desc[0] < 2)
        return -1;
    size_t length = desc[0] < got ? desc[0] : got;
    size_t end = 2;
    while (end + 1 < length && (desc[end] | desc[end + 1]) != 0)
        end += 2;
    return (int)(end - 2);
}

bool xhci_string_ascii(const uint8_t *desc, size_t got, char *out, size_t size)
{
    if (size == 0)
        return false;
    out[0] = '\0';
    int bytes = xhci_string_units(desc, got);
    if (bytes < 0)
        return false;
    size_t n = 0;
    for (int i = 0; i < bytes && n + 1 < size; i += 2) {
        uint16_t unit = (uint16_t)(desc[2 + i] | desc[3 + i] << 8);
        out[n++] = unit >= 0x20 && unit < 0x7F ? (char)unit : '?';
    }
    out[n] = '\0';
    return true;
}

bool xhci_string_serial(const uint8_t *desc, size_t got, struct msc_serial *out)
{
    memset(out, 0, sizeof *out);
    int bytes = xhci_string_units(desc, got);
    if (bytes < 0)
        return false;
    /* A length byte holds at most 255: 126 whole units, 252 bytes. */
    out->length = (uint32_t)bytes < MSC_SERIAL_BYTES ? (uint32_t)bytes : MSC_SERIAL_BYTES;
    memcpy(out->bytes, desc + 2, out->length);
    xhci_string_ascii(desc, got, out->text, sizeof out->text);
    return true;
}

/* A disk's serial number (string `index` of its device descriptor), in
 * the first language it offers (string 0; US English if it won't say):
 * one of the things that tell it apart when it comes back after a drop
 * (msc.c, K710). None if it has none or won't give it. A device that does
 * not answer string 0 in time is not asked again (a second time-out
 * would only add a second); one that answers with a STALL may still
 * have the serial in US English. A time-out does not end the device:
 * control_into recovers endpoint 0 (only a failed recovery would, as it
 * would for the next request anyway). */
static void read_serial(struct xhci *x, struct usb_device *d, uint8_t index)
{
    memset(&d->serial, 0, sizeof d->serial);
    if (index == 0)
        return;
    uint16_t language = 0x0409;
    uint32_t code = get_descriptor(x, d, 3, 0, 0, 4);
    if (code == CC_SUCCESS && d->buf[0] >= 4 && d->buf[1] == 3)
        language = (uint16_t)(d->buf[2] | d->buf[3] << 8);
    if (code == CC_TIMEOUT || d->broken ||
        get_descriptor(x, d, 3, index, language, 255) != CC_SUCCESS ||
        !xhci_string_serial(d->buf, 255, &d->serial))
        klog_detail("USB: port %u: device %04x:%04x gives no serial number", d->port,
                    d->vendor, d->product);
}

static bool attach(struct xhci *x, uint32_t port)
{
    uint8_t *config_copy = NULL;
    size_t config_length = 0;
    if ((x->port_major[port] != 3 && !port_reset(x, port)) ||
        (!(port_read(x, port) & PORT_ENABLED) && !port_reset(x, port))) {
        klog_warn("USB: port %u: the port didn't come up after a reset", port);
        return false;
    }
    uint8_t speed = (uint8_t)PORT_SPEED(port_read(x, port));

    struct usb_device *d = NULL;
    for (size_t i = 0; i < MAX_DEVICES && d == NULL; i++)
        if (!x->devices[i].used)
            d = &x->devices[i];
    if (d == NULL)
        return false;
    memset(d, 0, sizeof *d);
    d->used = true;
    d->port = (uint8_t)port;
    d->speed = speed;

    uint32_t slot = 0;
    uint32_t code = command(x, 0, TRB_TYPE(TRB_ENABLE_SLOT), &slot);
    if (code != CC_SUCCESS || slot == 0 || slot > x->max_slots) {
        klog_warn("USB: port %u: no device slot (error %u)", port, code);
        d->slot = 0;
        device_free(x, d);
        return false;
    }
    d->slot = (uint8_t)slot;
    d->out_ctx = dma_page(x, &d->out_phys);
    d->in_ctx = dma_page(x, &d->in_phys);
    d->buf = dma_page(x, &d->buf_phys);
    if (d->out_ctx == NULL || d->in_ctx == NULL || d->buf == NULL || !ring_init(x, &d->ep0))
        goto fail;
    x->dcbaa[slot] = d->out_phys;

    /* Address the device: slot context + endpoint 0. */
    uint16_t mps0 = speed == SPEED_LOW || speed == SPEED_FULL ? 8 : speed == SPEED_HIGH ? 64 : 512;
    in_ctx(x, d, 0)[1] = 0x3;                               /* add: slot, endpoint 0 */
    in_ctx(x, d, 1)[0] = (uint32_t)speed << 20 | 1u << 27;  /* 1 context entry */
    in_ctx(x, d, 1)[1] = port << 16;                        /* root hub port */
    volatile uint32_t *ep0 = in_ctx(x, d, 2);
    ep0[1] = 3u << 1 | 4u << 3 | (uint32_t)mps0 << 16;      /* 3 retries, control */
    ep0[2] = (uint32_t)d->ep0.phys | 1;                     /* dequeue + cycle */
    ep0[3] = (uint32_t)(d->ep0.phys >> 32);
    ep0[4] = 8;                                             /* average TRB length */
    code = command(x, d->in_phys, TRB_TYPE(TRB_ADDRESS_DEVICE) | slot << 24, NULL);
    if (code != CC_SUCCESS) {
        klog_warn("USB: port %u: the device didn't take an address (error %u)", port, code);
        goto fail;
    }
    thread_sleep_ms(10);

    /* The first 8 bytes of the device descriptor tell endpoint 0's size. */
    code = get_descriptor(x, d, 1, 0, 0, 8);
    if (code != CC_SUCCESS) {
        klog_warn("USB: port %u: no device descriptor (error %u)", port, code);
        goto fail;
    }
    uint16_t real_mps0 = speed >= SPEED_SUPER ? (uint16_t)(1u << (d->buf[7] & 15)) : d->buf[7];
    if (real_mps0 != 0 && real_mps0 != mps0) {
        in_ctx(x, d, 0)[0] = 0;
        in_ctx(x, d, 0)[1] = 0x2;                           /* endpoint 0 only */
        ep0[1] = 3u << 1 | 4u << 3 | (uint32_t)real_mps0 << 16;
        command(x, d->in_phys, TRB_TYPE(TRB_EVALUATE_CONTEXT) | slot << 24, NULL);
    }
    if (get_descriptor(x, d, 1, 0, 0, 18) != CC_SUCCESS)
        goto fail;
    d->vendor = (uint16_t)(d->buf[8] | d->buf[9] << 8);
    d->product = (uint16_t)(d->buf[10] | d->buf[11] << 8);
    d->bcd_usb = (uint16_t)(d->buf[2] | d->buf[3] << 8);
    d->device_class = d->buf[4];
    d->device_subclass = d->buf[5];
    d->device_protocol = d->buf[6];
    d->bcd_device = (uint16_t)(d->buf[12] | d->buf[13] << 8);
    uint8_t serial_index = d->buf[16];

    /* The configuration: its 9-byte header says the total length. */
    if (get_descriptor(x, d, 2, 0, 0, 9) != CC_SUCCESS)
        goto fail;
    uint16_t full = (uint16_t)(d->buf[2] | d->buf[3] << 8);
    uint16_t total = full > PAGE_SIZE ? PAGE_SIZE : full;
    if (total < 9 || get_descriptor(x, d, 2, 0, 0, total) != CC_SUCCESS)
        goto fail;
    uint8_t configuration = parse_configuration(d, d->buf, total);
    /* A camera: its whole configuration, for uvc.c (CAMERAS). */
    if (uvc_has_video(d->buf, total)) {
        config_copy = read_config(x, d, full, &config_length);
        if (config_copy == NULL)
            klog_warn("USB: port %u: camera %04x:%04x: its configuration (%u bytes) could "
                      "not be read", port, d->vendor, d->product, full);
    }
    if (d->hid_count == 0 && !d->msc && config_copy == NULL) {
        klog_info("USB: port %u: device %04x:%04x (%s) is not a keyboard, mouse, disk or "
                  "camera", port, d->vendor, d->product, speed_name(speed));
        x->unsupported = true;
        goto fail;
    }
    if (d->msc)
        read_serial(x, d, serial_index);    /* reuses d->buf: after its last use */
    if (control(x, d, 0x00, 9, configuration, 0, 0) != CC_SUCCESS)    /* SET_CONFIGURATION */
        goto fail;

    /* Each HID interface: its report format, then its endpoint. */
    uint32_t add = 1, last_dci = 1;
    for (size_t i = 0; i < d->hid_count; i++) {
        struct hid_endpoint *e = &d->hid[i];
        if (!setup_hid(x, d, e) || !ring_init(x, &e->ring))
            continue;
        e->buffer = dma_page(x, &e->buffer_phys);
        if (e->buffer == NULL)
            continue;
        if (e->max_packet == 0)
            e->max_packet = 8;
        if (e->max_packet > 1024)
            e->max_packet = 1024;
        volatile uint32_t *ep = in_ctx(x, d, 1u + e->dci);
        ep[0] = ep_interval(speed, e->interval) << 16;
        ep[1] = 3u << 1 | 7u << 3 | (uint32_t)e->max_packet << 16;   /* interrupt IN */
        ep[2] = (uint32_t)e->ring.phys | 1;
        ep[3] = (uint32_t)(e->ring.phys >> 32);
        ep[4] = e->max_packet | (uint32_t)e->max_packet << 16;      /* avg TRB, max ESIT */
        add |= 1u << e->dci;
        if (e->dci > last_dci)
            last_dci = e->dci;
        e->active = true;
    }
    if (d->msc) {
        bool ok = setup_bulk(x, d, &d->bulk_in) && setup_bulk(x, d, &d->bulk_out);
        for (size_t i = 0; ok && i < MSC_PAGES; i++)
            ok = (d->pages[i] = dma_page(x, &d->pages_phys[i])) != NULL;
        ok = ok && (d->msc_buf = dma_page(x, &d->msc_buf_phys)) != NULL;
        if (ok) {
            add |= 1u << d->bulk_in.dci | 1u << d->bulk_out.dci;
            if (d->bulk_in.dci > last_dci)
                last_dci = d->bulk_in.dci;
            if (d->bulk_out.dci > last_dci)
                last_dci = d->bulk_out.dci;
        } else {
            d->msc = false;
        }
    }
    if (add == 1 && config_copy == NULL) {
        klog_info("USB: port %u: device %04x:%04x: no interface we can use", port,
                  d->vendor, d->product);
        x->unsupported = true;
        goto fail;
    }
    /* A camera alone needs no endpoint yet: its stream's comes with the
     * alternate setting that has it (video_start). */
    if (add != 1) {
        in_ctx(x, d, 0)[0] = 0;
        in_ctx(x, d, 0)[1] = add;
        in_ctx(x, d, 1)[0] = (uint32_t)speed << 20 | last_dci << 27;
        code = command(x, d->in_phys, TRB_TYPE(TRB_CONFIGURE_ENDPOINT) | slot << 24, NULL);
        if (code != CC_SUCCESS) {
            klog_warn("USB: port %u: endpoints not configured (error %u)", port, code);
            goto fail;
        }
    }
    d->last_dci = (uint8_t)last_dci;

    x->port_device[port] = d;
    if (config_copy != NULL) {
        start_video(x, d, config_copy, config_length);    /* takes the copy */
        config_copy = NULL;
    }
    if (d->msc) {
        klog_ok("USB disk: %04x:%04x on port %u, %s", d->vendor, d->product, port,
                speed_name(speed));
        start_storage(x, d);
    }
    if (d->hid_count == 0)
        return true;
    const char *what = "";
    uint32_t devices = 0;
    for (size_t i = 0; i < d->hid_count; i++) {
        struct hid_endpoint *e = &d->hid[i];
        if (!e->active)
            continue;
        if (e->layout.keyboard) {
            devices |= INPUT_DEVICE_KEYBOARD;
            x->keyboards++;
        }
        if (e->layout.mouse) {
            devices |= INPUT_DEVICE_MOUSE;
            if (e->layout.wheel.size)
                devices |= INPUT_DEVICE_WHEEL;
            x->mice++;
        }
        queue_report(x, d, e);
    }
    if ((devices & INPUT_DEVICE_KEYBOARD) && (devices & INPUT_DEVICE_MOUSE))
        what = "keyboard and mouse";
    else if (devices & INPUT_DEVICE_KEYBOARD)
        what = "keyboard";
    else if (devices & INPUT_DEVICE_MOUSE)
        what = "mouse";
    else
        what = "input device (no keys or movement we understand)";
    input_devices_add(devices);
    klog_ok("USB %s: %04x:%04x on port %u, %s", what, d->vendor, d->product, port,
            speed_name(speed));
    char id[16];
    ksnprintf(id, sizeof id, "%04x:%04x", d->vendor, d->product);
    driver_attach(DRIVER_USB_HID, id);
    return true;

fail:
    kfree(config_copy);
    if (d->broken) {
        /* An endpoint could not be recovered: whatever DISABLE SLOT says,
         * a transfer may still be pending into these pages. */
        if (!x->failed)
            command(x, 0, TRB_TYPE(TRB_DISABLE_SLOT) | (uint32_t)d->slot << 24, NULL);
        device_forget_keeping_pages(x, d, "could not be recovered");
        return false;
    }
    if (d->slot != 0 &&
        command(x, 0, TRB_TYPE(TRB_DISABLE_SLOT) | (uint32_t)d->slot << 24, NULL) != CC_SUCCESS) {
        device_forget_keeping_pages(x, d, "did not disable");
        return false;
    }
    device_free(x, d);
    return false;
}

static void detach(struct xhci *x, uint32_t port)
{
    struct usb_device *d = x->port_device[port];
    x->port_device[port] = NULL;
    if (d == NULL)
        return;
    klog_info("USB: device %04x:%04x on port %u unplugged", d->vendor, d->product, port);
    video_gone(d, false);
    if (d->hid_count > 0) {
        char id[16];
        ksnprintf(id, sizeof id, "%04x:%04x", d->vendor, d->product);
        driver_detach(DRIVER_USB_HID, id);
    }
    uint32_t code = command(x, 0, TRB_TYPE(TRB_DISABLE_SLOT) | (uint32_t)d->slot << 24, NULL);
    if (code != CC_SUCCESS || d->broken) {
        device_forget_keeping_pages(x, d, d->broken ? "could not be recovered"
                                                    : "did not disable");
        return;
    }
    device_free(x, d);
}

#define ATTACH_TRIES    3

/* A flapping port (K1070; WHEN THINGS GO WRONG): more than REPLUGS_MAX
 * connect changes within REPLUG_WINDOW_MS and it rests until it has been
 * still for REPLUG_QUIET_MS. A person plugging a stick in and out a few
 * times stays well inside the limit. */
#define REPLUGS_MAX         8
#define REPLUG_WINDOW_MS    60000
#define REPLUG_QUIET_MS     15000

static void publish_devices(struct xhci *x);

/*
 * May `port` be tried now? `replugged`: a connect change was seen at this
 * scan. Each re-plug outside a resting time starts the attach tries
 * afresh (port_failed 0), as before K1070 - but only REPLUGS_MAX of them
 * in a window; one more and the port rests, its log line saying why and
 * how it comes back. A resting port is not tried; every connect change
 * while it rests pushes its end back; once still for replug_quiet_ms, it
 * is tried again with fresh counts. Lock held.
 */
static bool port_replug_allowed(struct xhci *x, uint32_t port, bool replugged, uint64_t now)
{
    if (x->port_resting[port]) {
        if (replugged) {
            x->port_last_replug[port] = now;
            return false;
        }
        if (now - x->port_last_replug[port] < x->replug_quiet_ms)
            return false;
        x->port_resting[port] = false;
        x->port_replugs[port] = 0;
        x->port_failed[port] = 0;
        klog_info("USB: port %u: still for %u s; the device there is tried again", port,
                  x->replug_quiet_ms / 1000);
        return true;
    }
    if (!replugged)
        return true;
    x->port_last_replug[port] = now;
    if (x->port_replugs[port] == 0 || now - x->port_window_start[port] >= x->replug_window_ms) {
        x->port_window_start[port] = now;
        x->port_replugs[port] = 0;
    }
    if (++x->port_replugs[port] > x->replugs_max) {
        x->port_resting[port] = true;
        klog_warn("USB: port %u: the device there connected or disconnected more than %u times "
                  "in %u s; the port is left alone until it stays still for %u s (unplug it "
                  "and wait - it is tried again by itself then)", port, x->replugs_max,
                  x->replug_window_ms / 1000, x->replug_quiet_ms / 1000);
        return false;
    }
    x->port_failed[port] = 0;
    return true;
}

static void scan_ports(struct xhci *x)
{
    for (uint32_t port = 1; port <= x->max_ports && !x->failed; port++) {
        uint32_t v = port_read(x, port);
        bool changed = (v & PORT_CHANGES) != 0;
        port_clear_changes(x, port);
        bool connected = (v & PORT_CONNECTED) != 0;
        bool replugged = (v & PORT_CONNECT_CHANGE) != 0;
        if ((!connected || changed) && x->port_device[port] != NULL && (!connected || replugged))
            detach(x, port);
        /* Only a re-plug (or an empty port) starts the tries afresh, and
         * re-plugs are counted (port_replug_allowed): a port reset's or an
         * error's change bit is not a new device. */
        bool allowed = port_replug_allowed(x, port, replugged, timer_uptime_ms());
        if (!connected && !x->port_resting[port])
            x->port_failed[port] = 0;
        if (allowed && connected && x->port_device[port] == NULL &&
            x->port_failed[port] < ATTACH_TRIES) {
            thread_sleep_ms(100);           /* let the plug settle (debounce) */
            if (!(port_read(x, port) & PORT_CONNECTED))
                continue;
            x->unsupported = false;
            x->attaches++;
            if (!attach(x, port) && x->unsupported)
                x->port_failed[port] = ATTACH_TRIES;        /* no point trying again */
            else if (x->port_device[port] == NULL &&
                     ++x->port_failed[port] == ATTACH_TRIES)   /* then: after a re-plug */
                klog_warn("USB: port %u: giving up on the device there (unplug and "
                          "plug it in again to retry)", port);
        }
    }
    publish_devices(x);
}

static void hex2(char *out, uint8_t v)
{
    static const char digits[] = "0123456789abcdef";
    out[0] = digits[v >> 4];
    out[1] = digits[v & 15];
}

/* Copy the device list for xhci_describe (see WHEN THINGS GO WRONG).
 * Lock held. */
static void publish_devices(struct xhci *x)
{
    struct hwinfo_usb_device list[MAX_DEVICES];
    uint32_t count = 0;
    for (size_t i = 0; i < MAX_DEVICES; i++) {
        const struct usb_device *d = &x->devices[i];
        if (!d->used || d->slot == 0 || d->broken)
            continue;
        struct hwinfo_usb_device *u = &list[count++];
        memset(u, 0, sizeof *u);
        u->port = d->port;
        u->speed = d->speed;
        u->slot = d->slot;
        u->device_class = d->device_class;
        u->device_subclass = d->device_subclass;
        u->device_protocol = d->device_protocol;
        u->vendor = d->vendor;
        u->product = d->product;
        u->usb_version = d->bcd_usb;
        u->device_version = d->bcd_device;
        for (size_t h = 0; h < d->hid_count; h++) {
            if (!d->hid[h].active)
                continue;
            if (d->hid[h].layout.keyboard)
                u->kinds |= HWINFO_USB_KEYBOARD;
            if (d->hid[h].layout.mouse)
                u->kinds |= HWINFO_USB_MOUSE;
            if (!d->hid[h].layout.keyboard && !d->hid[h].layout.mouse)
                u->kinds |= HWINFO_USB_HID_OTHER;
        }
        if (d->msc)
            u->kinds |= HWINFO_USB_STORAGE;
        if (d->camera != NULL)
            u->kinds |= HWINFO_USB_CAMERA;
        if (x->pci != NULL) {
            char *p = u->controller_pci;            /* "00:14.0" */
            hex2(p, x->pci->bus);
            p[2] = ':';
            hex2(p + 3, x->pci->slot);
            p[5] = '.';
            p[6] = (char)('0' + (x->pci->function & 7));
            p[7] = '\0';
        }
    }
    uint64_t flags = spin_lock_irqsave(&x->summary_lock);
    memcpy(x->summary, list, count * sizeof list[0]);
    x->summary_count = count;
    spin_unlock_irqrestore(&x->summary_lock, flags);
}

/* A broken camera's light (a review found it could stay on): disabling
 * its slot stops the controller's transfers, but the camera keeps its
 * streaming alternate setting, and nothing can tell it otherwise - its
 * control endpoint is what broke. So its USB 2 port is disabled (PED
 * written 1, xHCI 1.2 section 5.4.8): no more SOFs, and a device without
 * bus activity for 3 ms suspends (USB 2.0 section 7.1.7.6), where it may
 * draw only suspend current - the sensor and its light go off. A USB 3
 * port can't be disabled that way (Linux's xhci-hub.c leaves SuperSpeed
 * ports enabled too); laptop webcams are USB 2 (K692 notes it). Plugged
 * in again, the port is reset and the camera attached afresh. */
static void camera_port_off(struct xhci *x, uint32_t port)
{
    if (x->port_major[port] == 3)
        return;
    uint32_t v = port_read(x, port);
    port_write(x, port, (v & (PORT_KEEP)) | PORT_ENABLED);
    x->camera_ports_off++;
    klog_warn("USB: port %u: the broken camera's port is turned off (its light with it)", port);
}

/* Devices marked broken (recover_endpoint): forgotten, pages kept; the
 * port is not tried again until the device is plugged in again. Lock
 * held, controller not failed (its reset forgets every device anyway). */
static void retire_broken(struct xhci *x)
{
    bool any = false;
    for (uint32_t port = 1; port <= x->max_ports; port++) {
        struct usb_device *d = x->port_device[port];
        if (d == NULL || !d->broken)
            continue;
        x->port_device[port] = NULL;
        /* Not tried again until plugged in again - unless it only needs
         * the reset its next attach makes (reset_port, K716). */
        x->port_failed[port] = d->reset_port ? 0 : ATTACH_TRIES;
        bool camera = d->camera != NULL;
        video_gone(d, true);
        if (d->hid_count > 0) {
            char id[16];
            ksnprintf(id, sizeof id, "%04x:%04x", d->vendor, d->product);
            driver_detach(DRIVER_USB_HID, id);
        }
        /* The slot is disabled (stopping all its endpoints) if the
         * controller will; the pages stay either way. */
        command(x, 0, TRB_TYPE(TRB_DISABLE_SLOT) | (uint32_t)d->slot << 24, NULL);
        if (camera)
            camera_port_off(x, port);
        device_forget_keeping_pages(x, d, "could not be recovered");
        any = true;
    }
    if (any)
        publish_devices(x);
}

/* Keyboard and mouse endpoints whose report ended in an error (noted by
 * handle_event): recover each and queue the next report; more than
 * HID_ERRORS_PER_SECOND in a second and it is given up. Lock held; from
 * the controller's thread only (the recovery runs commands). */
static void recover_hid(struct xhci *x)
{
    uint64_t now = timer_uptime_ms();
    bool changed = false;
    for (size_t i = 0; i < MAX_DEVICES && !x->failed; i++) {
        struct usb_device *d = &x->devices[i];
        for (size_t j = 0; d->used && !d->broken && j < d->hid_count; j++) {
            struct hid_endpoint *e = &d->hid[j];
            if (!e->active || !e->needs_recovery)
                continue;
            e->needs_recovery = false;
            /* A report lost: no key stays pressed by it. */
            hid_release_all(&e->state);
            if (e->errors == 0 || now - e->error_window_ms >= 1000) {
                e->error_window_ms = now;
                e->errors = 0;
            }
            if (++e->errors > HID_ERRORS_PER_SECOND) {
                klog_warn("USB: device %04x:%04x on port %u: more than %u report errors in "
                          "a second (last code %u); its reports are no longer read",
                          d->vendor, d->product, d->port, HID_ERRORS_PER_SECOND,
                          e->error_code);
                e->active = false;
                changed = true;
                continue;
            }
            /* The commands below wait for events and handle the others
             * meanwhile (wait_event): one for this endpoint now names the
             * ring being moved past, so it is ignored - acted on, it would
             * queue a report beside the one queued below (K18's storm). */
            e->recovering = true;
            bool recovered = recover_endpoint(x, d, e->dci, &e->ring);
            if (recovered && e->error_code == CC_STALL)
                control(x, d, 0x02, 1, 0, e->address, 0);  /* CLEAR_FEATURE(HALT) */
            e->recovering = false;
            if (!recovered)
                break;                  /* broken: retire_broken forgets it */
            if (!d->broken)
                queue_report(x, d, e);
        }
    }
    if (changed)
        publish_devices(x);
}

/* ---------------------------------------------------- controller -- */

/* Take the controller from the BIOS (xHCI 7.1, "USB legacy support"). */
static void take_from_bios(struct xhci *x)
{
    uint32_t offset = (rd32(x->cap, CAP_HCCPARAMS1) >> 16) * 4;
    /* Bounded by the mapping: a capability list pointing past it (or
     * looping) must not walk off into other memory. */
    for (int guard = 0; offset != 0 && offset + 12 <= x->cap_size && guard < 256; guard++) {
        uint32_t v = rd32(x->cap, offset);
        uint8_t id = v & 0xFF;
        if (id == 1) {
            if (v & (1u << 16)) {
                *(volatile uint8_t *)(x->cap + offset + 3) = 1;     /* "the OS wants it" */
                uint64_t deadline = timer_deadline_ms(1000);
                while ((rd32(x->cap, offset) & (1u << 16)) && timer_ticks() < deadline)
                    thread_sleep_ms(1);
                if (rd32(x->cap, offset) & (1u << 16)) {
                    klog_warn("USB: the BIOS didn't let go of the controller; taking it anyway");
                    *(volatile uint8_t *)(x->cap + offset + 2) = 0;
                }
            }
            /* No more SMIs to the BIOS; clear the ones pending. */
            uint32_t ctl = rd32(x->cap, offset + 4);
            wr32(x->cap, offset + 4, (ctl & ~0x000E1FEEu) | 0xE0000000u);
        } else if (id == 2) {
            /* "Supported protocol": which ports are USB 2, which USB 3. */
            uint8_t major = (uint8_t)(v >> 24);
            uint32_t ports = rd32(x->cap, offset + 8);
            uint32_t first = ports & 0xFF, count = (ports >> 8) & 0xFF;
            for (uint32_t p = first; p < first + count && p <= MAX_PORTS; p++)
                if (p >= 1)
                    x->port_major[p] = major;
        }
        uint32_t next = (v >> 8) & 0xFF;
        offset = next ? offset + next * 4 : 0;
    }
}

/* A new controller structure's settings (zeroed memory before). */
static void xhci_defaults(struct xhci *x)
{
    x->command_timeout_ms = COMMAND_TIMEOUT_MS;
    x->abort_timeout_ms = ABORT_TIMEOUT_MS;
    x->bulk_timeout_ms = BULK_TIMEOUT_MS;
    x->replugs_max = REPLUGS_MAX;
    x->replug_window_ms = REPLUG_WINDOW_MS;
    x->replug_quiet_ms = REPLUG_QUIET_MS;
    x->summary_lock = (struct spinlock)SPINLOCK_INIT("usb summary");
    /* Here, not in interrupts_setup: xhci_iommu_stopped (K1050) ups it
     * whether or not interrupts came, a fake controller's too. */
    semaphore_init(&x->wake, 0, "usb");
}

/*
 * WHEN SETTING UP FAILS (K19)
 * A controller that won't come out of reset, or won't run, is given up.
 * What it may still write decides what is given back:
 *  - Before its registers were told where the rings are (DCBAAP, CRCR,
 *    ERSTBA), it knows none of our pages: they all go back, and so does
 *    the mapping of its registers.
 *  - From then on (we also tried to make it run) it may write to any of
 *    them at any moment - a controller that "failed" may just be slow -
 *    so the pages are kept for good, as the disk drivers do with a port
 *    that won't stop (K67). We still ask it to stop and drop our mapping
 *    of its registers: nothing here touches them again.
 * Either way it is a few pages, once per boot, on a broken controller.
 */
enum bring_up {
    BRING_UP_RUNNING,
    BRING_UP_FAILED,                    /* it knows none of our pages     */
    BRING_UP_FAILED_PROGRAMMED,         /* it has their addresses: kept   */
};

static uint64_t controllers_leaked;     /* given up with their pages kept */

/* Every page set up for the controller itself (not for devices). Only
 * when it never had their addresses, or for pretend hardware. */
static void free_controller_pages(struct xhci *x)
{
    for (uint32_t i = 0; i < x->scratch_count; i++)
        dma_free(x->scratch_pages[i], 0);
    kfree(x->scratch_pages);
    x->scratch_pages = NULL;
    x->scratch_count = 0;
    dma_free(x->scratch_array, x->scratch_array_phys);
    x->scratch_array = NULL;
    dma_free(x->dcbaa, x->dcbaa_phys);
    x->dcbaa = NULL;
    dma_free(x->erst, x->erst_phys);
    x->erst = NULL;
    dma_free((void *)x->events, x->events_phys);
    x->events = NULL;
    ring_free(&x->cmd);
}

/* Reset the controller, give it its rings and make it run. x->cap and
 * x->cap_size are set (a mapping of BAR 0, or pretend registers). */
static enum bring_up bring_up(struct xhci *x)
{
    /* The register blocks must lie inside the mapping (a BAR of a few KiB
     * and offsets pointing past it would be stray accesses). */
    uint32_t rts = rd32(x->cap, CAP_RTSOFF) & ~0x1Fu, dbs = rd32(x->cap, CAP_DBOFF) & ~0x3u;
    uint32_t oplen = rd32(x->cap, CAP_LENGTH) & 0xFF;
    if (x->cap_size < 0x1000 || rts >= x->cap_size - 0x40 || dbs >= x->cap_size - 4) {
        klog_warn("USB: controller registers outside BAR 0; not used");
        return BRING_UP_FAILED;
    }
    x->op = x->cap + oplen;
    x->rt = x->cap + rts;
    x->doorbells = (volatile uint32_t *)(x->cap + dbs);
    uint32_t hcs1 = rd32(x->cap, CAP_HCSPARAMS1);
    uint32_t hcs2 = rd32(x->cap, CAP_HCSPARAMS2);
    uint32_t hcc1 = rd32(x->cap, CAP_HCCPARAMS1);
    x->max_slots = hcs1 & 0xFF;
    if (x->max_slots > 32)
        x->max_slots = 32;
    /* Every slot's doorbell, and the controller's, inside the mapping too
     * (audit 2: only the first was checked). */
    if ((uint64_t)dbs + 4ull * (x->max_slots + 1) > x->cap_size) {
        klog_warn("USB: controller doorbells outside BAR 0; not used");
        return BRING_UP_FAILED;
    }
    x->max_ports = (hcs1 >> 24) & 0xFF;
    if (x->max_ports > MAX_PORTS)
        x->max_ports = MAX_PORTS;
    x->ctx_size = (hcc1 & (1u << 2)) ? 64 : 32;
    x->addr64 = (hcc1 & 1) != 0;

    take_from_bios(x);

    /* Stop, then reset. */
    if (!(rd32(x->op, OP_USBSTS) & STS_HALTED)) {
        wr32(x->op, OP_USBCMD, rd32(x->op, OP_USBCMD) & ~CMD_RUN);
        wait_reg(x->op, OP_USBSTS, STS_HALTED, STS_HALTED, 100);
    }
    wr32(x->op, OP_USBCMD, CMD_RESET);
    thread_sleep_ms(2);                 /* some Intel controllers hang if read too soon */
    if (!wait_reg(x->op, OP_USBCMD, CMD_RESET, 0, 1000) ||
        !wait_reg(x->op, OP_USBSTS, STS_NOT_READY, 0, 1000)) {
        klog_warn("USB: the controller didn't come out of reset");
        return BRING_UP_FAILED;
    }
    if (!(rd32(x->op, OP_PAGESIZE) & 1)) {
        klog_warn("USB: the controller doesn't do 4 KiB pages");
        return BRING_UP_FAILED;
    }

    /* Device context array, with the scratchpad pages in entry 0. */
    x->dcbaa = dma_page(x, &x->dcbaa_phys);
    if (x->dcbaa == NULL)
        return BRING_UP_FAILED;
    uint32_t scratchpads = ((hcs2 >> 27) & 0x1F) | ((hcs2 >> 21) & 0x1F) << 5;
    if (scratchpads > PAGE_SIZE / 8) {
        klog_warn("USB: the controller wants %u scratchpad pages; not used", scratchpads);
        return BRING_UP_FAILED;
    }
    if (scratchpads > 0) {
        x->scratch_array = dma_page(x, &x->scratch_array_phys);
        x->scratch_pages = kmalloc(scratchpads * sizeof *x->scratch_pages);
        if (x->scratch_array == NULL || x->scratch_pages == NULL)
            return BRING_UP_FAILED;
        for (uint32_t i = 0; i < scratchpads; i++) {
            phys_addr_t page;
            void *virt = dma_page(x, &page);
            if (virt == NULL)
                return BRING_UP_FAILED;
            x->scratch_pages[x->scratch_count++] = virt;
            x->scratch_array[i] = page;
        }
        x->dcbaa[0] = x->scratch_array_phys;
    }

    /* Command ring and event ring. */
    x->erst = dma_page(x, &x->erst_phys);
    x->events = dma_page(x, &x->events_phys);
    if (!ring_init(x, &x->cmd) || x->erst == NULL || x->events == NULL)
        return BRING_UP_FAILED;
    x->erst[0] = x->events_phys;
    x->erst[1] = RING_TRBS;             /* segment size, in TRBs */
    x->ev_dequeue = 0;
    x->ev_cycle = 1;

    /* From here on the controller has our pages' addresses. */
    wr32(x->op, OP_CONFIG, x->max_slots);
    wr64(x->op, OP_DCBAAP, x->dcbaa_phys);
    wr64(x->op, OP_CRCR, x->cmd.phys | 1);
    wr32(x->rt, IR0_ERSTSZ, 1);
    wr64(x->rt, IR0_ERDP, x->events_phys);
    wr64(x->rt, IR0_ERSTBA, x->erst_phys);
    wr32(x->op, OP_USBCMD, CMD_RUN);
    if (!wait_reg(x->op, OP_USBSTS, STS_HALTED, 0, 100)) {
        klog_warn("USB: the controller didn't start");
        return BRING_UP_FAILED_PROGRAMMED;
    }
    return BRING_UP_RUNNING;
}

/* After a failed bring_up(): give back what is safe (above), and leave
 * no pointer into the registers or the controller's pages in x. */
static void give_up(struct xhci *x, enum bring_up how)
{
    if (how == BRING_UP_FAILED) {
        free_controller_pages(x);
    } else {
        /* Ask it to stop; whether it does or not, the pages stay. */
        wr32(x->op, OP_USBCMD, rd32(x->op, OP_USBCMD) & ~CMD_RUN);
        __atomic_add_fetch(&controllers_leaked, 1, __ATOMIC_RELAXED);
        kfree(x->scratch_pages);        /* our list of them, not the pages */
        x->scratch_pages = NULL;
        x->scratch_count = 0;
        x->scratch_array = NULL;
        x->dcbaa = NULL;
        x->erst = NULL;
        x->events = NULL;
        x->cmd.trbs = NULL;
    }
    if (x->mapped)
        vmm_unmap_physical((void *)x->cap, x->cap_size);
    x->mapped = false;
    x->cap = x->op = x->rt = NULL;
    x->doorbells = NULL;
}

/* ---- interrupts --------------------------------------------------- */

static void xhci_interrupt(void *context)
{
    struct xhci *x = context;
    __atomic_add_fetch(&x->interrupts, 1, __ATOMIC_RELAXED);
    semaphore_up(&x->wake);
}

/* The proof: a No Op command makes the controller post a command
 * completion event, and with it an interrupt. The interrupter is enabled
 * again first, now that the messages are on: some controllers (QEMU's)
 * only tie an interrupter to its vector when it is enabled while MSI-X
 * is on. */
static bool prove_interrupt(void *context)
{
    struct xhci *x = context;
    wr32(x->rt, IR0_IMAN, IMAN_IP);
    wr32(x->rt, IR0_IMAN, IMAN_IE | IMAN_IP);
    return command(x, 0, TRB_TYPE(TRB_NOOP_COMMAND), NULL) == CC_SUCCESS;
}

/* Interrupter 0 on a message vector, if it proves itself. */
static void interrupts_setup(struct xhci *x)
{
    char name[24];
    ksnprintf(name, sizeof name, "xHCI %02x:%02x.%u", x->pci->bus, x->pci->slot,
              x->pci->function);
    struct pci_msi_request r = {
        .name = name, .vectors = 1, .min_vectors = 1,
        .allow_msix = true, .allow_msi = true,
        .handlers = { xhci_interrupt }, .contexts = { x },
        .cpu = -1,
        .prove = prove_interrupt, .prove_context = x, .prove_vector = 0,
    };
    /* The interrupter: moderated to at most one interrupt per 40 us,
     * enabled, and the controller's interrupts on. */
    wr32(x->rt, IR0_IMOD, IMOD_40US);
    wr32(x->rt, IR0_IMAN, IMAN_IE | IMAN_IP);
    wr32(x->op, OP_USBCMD, rd32(x->op, OP_USBCMD) | CMD_INTE);
    const char *why;
    int err = pci_msi_enable(&x->msi, x->pci, &r, &why);
    interrupt_ack(x);
    if (err < 0) {
        /* Back to polling: no interrupter interrupts at all. */
        wr32(x->op, OP_USBCMD, rd32(x->op, OP_USBCMD) & ~CMD_INTE);
        wr32(x->rt, IR0_IMAN, IMAN_IP);
        if (err == -ENODEV)
            klog_detail("%s: polled (%s)", name, why);
        else
            klog_warn("%s: no interrupts (%s); polled every 2 ms as before", name, why);
        return;
    }
    x->irq = true;
}

static void power_ports(struct xhci *x);

static bool start(struct xhci *x)
{
    const struct pci_bar *bar = &x->pci->bars[0];
    if (bar->address == 0 || bar->is_io) {
        klog_warn("USB: controller without registers (BAR 0)");
        return false;
    }
    pci_enable(x->pci, true);
    x->cap = vmm_map_physical(bar->address, bar->size, VMM_WRITE | VMM_UNCACHED);
    if (x->cap == NULL)
        return false;
    x->cap_size = bar->size;
    x->mapped = true;
    enum bring_up how = bring_up(x);
    if (how != BRING_UP_RUNNING) {
        give_up(x, how);
        return false;
    }

    power_ports(x);
    interrupts_setup(x);
    char irqs[96] = "polled";
    if (x->irq) {
        strlcpy(irqs, "interrupts by ", sizeof irqs);
        pci_msi_describe(&x->msi, irqs + strlen(irqs), sizeof irqs - strlen(irqs));
    }
    klog_ok("USB controller (xHCI %x.%02x) at %02x:%02x.%u: %u ports, %s",
            rd32(x->cap, 0) >> 24, (rd32(x->cap, 0) >> 16) & 0xFF,
            x->pci->bus, x->pci->slot, x->pci->function, x->max_ports, irqs);
    return true;
}

uint64_t xhci_controllers_leaked(void)
{
    return __atomic_load_n(&controllers_leaked, __ATOMIC_RELAXED);
}

int xhci_start_fake(volatile uint8_t *regs, size_t size, struct xhci_fake_pages *kept)
{
    memset(kept, 0, sizeof *kept);
    struct xhci *x = kzalloc(sizeof *x);
    if (x == NULL)
        return -ENOMEM;
    xhci_defaults(x);
    mutex_init(&x->lock, "usb test");
    x->cap = regs;
    x->cap_size = size;
    enum bring_up how = bring_up(x);
    if (how == BRING_UP_FAILED_PROGRAMMED) {
        /* Kept by give_up(): pretend hardware never writes them, so the
         * caller frees them. */
        kept->dcbaa = x->dcbaa;
        kept->erst = x->erst;
        kept->events = (void *)x->events;
        kept->cmd = (void *)x->cmd.trbs;
        kept->scratch_array = x->scratch_array;
        kept->scratch_count = x->scratch_count;
        for (uint32_t i = 0; i < x->scratch_count && i < XHCI_FAKE_SCRATCH; i++)
            kept->scratch_pages[i] = x->scratch_pages[i];
    }
    int result;
    if (how == BRING_UP_RUNNING) {
        free_controller_pages(x);
        result = XHCI_FAKE_RUNNING;
    } else {
        give_up(x, how);
        result = how == BRING_UP_FAILED ? XHCI_FAKE_FAILED : XHCI_FAKE_FAILED_PROGRAMMED;
    }
    kfree(x);
    return result;
}

/* Power the ports that are off (most come up powered). */
static void power_ports(struct xhci *x)
{
    bool powered = false;
    for (uint32_t port = 1; port <= x->max_ports; port++) {
        uint32_t v = port_read(x, port);
        if (!(v & PORT_POWER)) {
            port_write(x, port, (v & (PORT_KEEP)) | PORT_POWER);
            powered = true;
        }
    }
    if (powered)
        thread_sleep_ms(100);
}

/* Keep every page set up for the controller itself (it had their
 * addresses) and forget our pointers to them. */
static void keep_controller_pages(struct xhci *x)
{
    for (uint32_t i = 0; i < x->scratch_count; i++)
        keep_page(x, x->scratch_pages[i]);
    kfree(x->scratch_pages);            /* our list of them, not the pages */
    x->scratch_pages = NULL;
    x->scratch_count = 0;
    keep_page(x, x->scratch_array);
    keep_page(x, x->dcbaa);
    keep_page(x, x->erst);
    keep_page(x, x->events);
    keep_page(x, x->cmd.trbs);
    x->scratch_array = NULL;
    x->dcbaa = NULL;
    x->erst = NULL;
    x->events = NULL;
    x->cmd.trbs = NULL;
}

/*
 * The controller failed (HSE, HCE, a command ring that would not stop):
 * forget every device keeping its pages, keep the controller's own pages,
 * reset it and set it up again with new ones (bring_up, as at boot). Its
 * ports are scanned by the caller's next turn. Interrupts: the message
 * vector is still set up (the PCI function was not reset); the
 * interrupter is programmed again and must prove itself with a No Op,
 * else the controller is polled from now on. False: it could not be
 * started again, or it failed too often - it is left alone for good.
 * Lock held, from the controller's thread.
 */
static bool controller_restart(struct xhci *x)
{
    /* Stopped by the IOMMU: never reset (its DMA is forbidden), given up
     * like one gone from the bus - its devices forgotten below. */
    if (__atomic_load_n(&x->iommu_stop, __ATOMIC_ACQUIRE) != 0)
        x->gone = true;
    /* Its devices first, whatever comes next: a disk on it reads as
     * unplugged (unmounted), no key stays pressed. */
    for (uint32_t port = 1; port <= x->max_ports; port++) {
        struct usb_device *d = x->port_device[port];
        x->port_device[port] = NULL;
        x->port_failed[port] = 0;
        if (d != NULL)
            video_gone(d, true);
        if (d != NULL && d->hid_count > 0) {
            char id[16];
            ksnprintf(id, sizeof id, "%04x:%04x", d->vendor, d->product);
            driver_detach(DRIVER_USB_HID, id);
        }
    }
    for (size_t i = 0; i < MAX_DEVICES; i++)
        if (x->devices[i].used)
            device_forget_keeping_pages(x, &x->devices[i],
                                        x->gone ? "was on a controller that is gone"
                                                : "was on a controller being reset");
    publish_devices(x);
    if (x->gone)
        return false;
    if (x->resets >= CONTROLLER_RESETS_MAX) {
        x->gone = true;
        klog_fail("USB: the controller failed again after %u resets; it is no longer used",
                  x->resets);
        return false;
    }
    x->resets++;
    klog_warn("USB: resetting the controller (reset %u); its devices start again", x->resets);
    keep_controller_pages(x);
    __atomic_add_fetch(&controllers_leaked, 1, __ATOMIC_RELAXED);
    x->failed = false;

    enum bring_up how = bring_up(x);
    if (how != BRING_UP_RUNNING) {
        if (how == BRING_UP_FAILED)
            free_controller_pages(x);   /* it never had these */
        else
            keep_controller_pages(x);
        wr32(x->op, OP_USBCMD, rd32(x->op, OP_USBCMD) & ~CMD_RUN);
        x->gone = true;
        klog_fail("USB: the controller did not start again; it is no longer used");
        return false;
    }
    power_ports(x);
    if (x->irq) {
        uint64_t before = __atomic_load_n(&x->interrupts, __ATOMIC_RELAXED);
        wr32(x->rt, IR0_IMOD, IMOD_40US);
        wr32(x->rt, IR0_IMAN, IMAN_IE | IMAN_IP);
        wr32(x->op, OP_USBCMD, rd32(x->op, OP_USBCMD) | CMD_INTE);
        bool answered = command(x, 0, TRB_TYPE(TRB_NOOP_COMMAND), NULL) == CC_SUCCESS;
        uint64_t deadline = timer_deadline_ms(100);
        while (__atomic_load_n(&x->interrupts, __ATOMIC_RELAXED) == before &&
               timer_ticks() < deadline)
            thread_sleep_ms(1);
        if (!answered || __atomic_load_n(&x->interrupts, __ATOMIC_RELAXED) == before) {
            x->irq = false;
            wr32(x->op, OP_USBCMD, rd32(x->op, OP_USBCMD) & ~CMD_INTE);
            wr32(x->rt, IR0_IMAN, IMAN_IP);
            klog_warn("USB: no interrupt after the reset; the controller is polled");
        }
        interrupt_ack(x);
    }
    klog_ok("USB: the controller runs again after the reset");
    return true;
}

/* The running controllers, for xhci_describe (a running controller is
 * never freed: its thread serves it for good). */
#define CONTROLLERS_MAX 8
static struct xhci *running[CONTROLLERS_MAX];
static volatile uint32_t running_count;

/*
 * The IOMMU stopped the controller (iommu.h STOPPED DEVICES): its thread,
 * without its lock. Flag it and wake the waits (the controller's thread
 * and a wait under the lock - a command, a disk's recovery - share the
 * semaphore: twice; a disk's transfer waiting without the lock looks at
 * the controller at least every 5 ms, K1190). Not `lock` - a command may
 * hold it for seconds.
 */
static void xhci_iommu_stopped(const struct pci_device *pci, enum iommu_stop_reason why,
                               void *context)
{
    struct xhci *x = context;
    __atomic_store_n(&x->iommu_stop, (int)why, __ATOMIC_RELEASE);
    semaphore_up(&x->wake);
    semaphore_up(&x->wake);
    iommu_report_stop(DRIVER_XHCI, pci, "USB controller", why);
}

static int xhci_thread(void *argument)
{
    struct xhci *x = argument;
    mutex_lock(&x->lock);
    char where[16];
    driver_pci_name(x->pci, where);
    if (!start(x)) {
        /* start() gave back what was safe. Nothing else knows x (no
         * device was attached, so no disk thread holds it). */
        msc_boot_scan_end();            /* (no first scan: its sticks wait for none) */
        mutex_unlock(&x->lock);
        kfree(x);
        driver_fail(DRIVER_XHCI, where, "could not be started (the kernel log says why)");
        return 1;
    }
    driver_attach(DRIVER_XHCI, where);
    /* x lives for good from here: told at once if the IOMMU stops it
     * (K1050; -ENODEV: no IOMMU guards it). */
    (void)iommu_on_stop(x->pci, xhci_iommu_stopped, x);
    uint32_t slot = __atomic_fetch_add(&running_count, 1, __ATOMIC_ACQ_REL);
    if (slot < CONTROLLERS_MAX)
        __atomic_store_n(&running[slot], x, __ATOMIC_RELEASE);
    x->boot_scan = true;
    scan_ports(x);
    x->boot_scan = false;
    msc_boot_scan_end();                /* its boot sticks are all announced */
    if (first_controller == NULL)
        __atomic_store_n(&first_controller, x, __ATOMIC_RELEASE);
    mutex_unlock(&x->lock);
    uint64_t next_scan = timer_deadline_ms(250);
    for (;;) {
        mutex_lock(&x->lock);
        x->wakeups++;
        if (x->gone) {
            /* Given up: its registers are never touched again. */
            mutex_unlock(&x->lock);
            thread_sleep_ms(1000);
            continue;
        }
        struct trb ev;
        while (next_event(x, &ev))
            handle_event(x, &ev);
        recover_hid(x);
        recover_video(x);
        if (!x->failed)
            retire_broken(x);
        if (timer_ticks() >= next_scan || x->failed ||
            __atomic_load_n(&x->iommu_stop, __ATOMIC_ACQUIRE) != 0) {
            if (controller_check(x) || (controller_restart(x) && !x->failed))
                scan_ports(x);
            next_scan = timer_deadline_ms(250);
        }
        tick_keyboards(x);
        /* How long to sleep: with interrupts, until one comes - or the
         * next port scan, or the next key repeat (10 ms steps while a key
         * is held). Without, 2 ms as always. */
        uint32_t sleep_ms = 2;
        if (x->irq) {
            uint64_t now = timer_ticks();
            sleep_ms = next_scan > now ? (uint32_t)(next_scan - now) : 1;
            for (size_t i = 0; i < MAX_DEVICES; i++)
                for (size_t j = 0; x->devices[i].used && j < x->devices[i].hid_count; j++)
                    if (hid_repeating(&x->devices[i].hid[j].state) && sleep_ms > 10)
                        sleep_ms = 10;
        }
        mutex_unlock(&x->lock);
        wait_for_events(x, sleep_ms);
    }
    return 0;
}

uint64_t xhci_storage_commands(void)
{
    return __atomic_load_n(&storage_commands, __ATOMIC_RELAXED);
}

int xhci_bench_noop(uint64_t *ns)
{
    struct xhci *x = __atomic_load_n(&first_controller, __ATOMIC_ACQUIRE);
    if (x == NULL)
        return -ENODEV;
    mutex_lock(&x->lock);
    uint64_t start = timer_uptime_ns();
    uint32_t code = command(x, 0, TRB_TYPE(TRB_NOOP_COMMAND), NULL);
    *ns = timer_uptime_ns() - start;
    mutex_unlock(&x->lock);
    return code == CC_SUCCESS ? 0 : -EIO;
}

void xhci_test_interrupt_info(struct xhci_interrupt_info *out)
{
    memset(out, 0, sizeof *out);
    struct xhci *x = __atomic_load_n(&first_controller, __ATOMIC_ACQUIRE);
    if (x == NULL)
        return;
    mutex_lock(&x->lock);
    out->present = true;
    out->mode = x->msi.mode;
    out->irq = x->irq;
    out->interrupts = __atomic_load_n(&x->interrupts, __ATOMIC_RELAXED);
    out->wakeups = x->wakeups;
    mutex_unlock(&x->lock);
}

size_t xhci_init(void)
{
    size_t started = 0;
    for (size_t n = 0;; n++) {
        const struct pci_device *pci = pci_find_class(0x0C, 0x03, 0x30, n);
        if (pci == NULL)
            break;
        struct xhci *x = kmalloc(sizeof *x);
        if (x == NULL)
            break;
        memset(x, 0, sizeof *x);
        x->pci = pci;
        xhci_defaults(x);
        mutex_init(&x->lock, "usb");
        /* Its first scan counted before any controller's thread runs, so
         * no boot stick takes a name before every controller has said
         * which sticks it has (K1425). */
        msc_boot_scan_begin();
        struct thread *t = thread_create("usb", xhci_thread, x);
        if (t == NULL) {
            msc_boot_scan_end();
            kfree(x);
            break;
        }
        thread_detach(t);
        started++;
    }
    return started;
}

/*
 * For the System Monitor (SYS_HWINFO): every device the controllers set
 * up, from what attach() already learned - no request goes to a device.
 * Read from each controller's copy of its list (publish_devices) under a
 * spinlock: never behind the controller's lock, which a disk command may
 * hold for 20 s.
 */
static void describe_controller(struct xhci *x, uint8_t index, struct hwinfo_usb *out)
{
    uint64_t flags = spin_lock_irqsave(&x->summary_lock);
    for (uint32_t i = 0; i < x->summary_count; i++) {
        if (out->count >= HWINFO_USB_MAX) {
            out->h.flags |= HWINFO_FLAG_TRUNCATED;
            break;
        }
        out->devices[out->count] = x->summary[i];
        out->devices[out->count].controller = index;
        out->count++;
    }
    spin_unlock_irqrestore(&x->summary_lock, flags);
}

void xhci_describe(struct hwinfo_usb *out)
{
    out->count = 0;
    uint32_t controllers = __atomic_load_n(&running_count, __ATOMIC_ACQUIRE);
    if (controllers > CONTROLLERS_MAX)
        controllers = CONTROLLERS_MAX;
    out->controllers = controllers;
    for (uint32_t c = 0; c < controllers; c++) {
        struct xhci *x = __atomic_load_n(&running[c], __ATOMIC_ACQUIRE);
        if (x != NULL)
            describe_controller(x, (uint8_t)c, out);
    }
}

/* ---- pretend hardware, for the kernel tests (xhci.h) ------------------ */

struct xhci *xhci_test_fake_running(volatile uint8_t *regs, size_t size, uint32_t timeout_ms)
{
    struct xhci *x = kzalloc(sizeof *x);
    if (x == NULL)
        return NULL;
    xhci_defaults(x);
    x->command_timeout_ms = x->abort_timeout_ms = timeout_ms;
    mutex_init(&x->lock, "usb test");
    x->cap = regs;
    x->cap_size = size;
    enum bring_up how = bring_up(x);
    if (how != BRING_UP_RUNNING) {
        free_controller_pages(x);
        kfree(x);
        return NULL;
    }
    return x;
}

/* A device on port 1, slot 1, as attach() leaves one: a disk (bulk IN
 * at index 3, OUT at 4) or a boot keyboard (interrupt IN at index 3). */
int xhci_test_fake_device(struct xhci *x, bool keyboard)
{
    mutex_lock(&x->lock);
    struct usb_device *d = &x->devices[0];
    memset(d, 0, sizeof *d);
    d->used = true;
    d->slot = 1;
    d->port = 1;
    d->speed = SPEED_HIGH;
    d->vendor = 0x1234;
    d->product = keyboard ? 0x0001 : 0x0002;
    d->out_ctx = dma_page(x, &d->out_phys);
    d->in_ctx = dma_page(x, &d->in_phys);
    d->buf = dma_page(x, &d->buf_phys);
    bool ok = d->out_ctx != NULL && d->in_ctx != NULL && d->buf != NULL &&
              ring_init(x, &d->ep0);
    if (keyboard) {
        struct hid_endpoint *e = &d->hid[0];
        d->hid_count = 1;
        e->address = 0x81;
        e->dci = 3;
        e->max_packet = 8;
        hid_boot_keyboard(&e->layout);
        ok = ok && ring_init(x, &e->ring) && (e->buffer = dma_page(x, &e->buffer_phys)) != NULL;
        e->active = ok;
    } else {
        d->msc = true;
        d->bulk_in = (struct bulk_endpoint){ .address = 0x81, .dci = 3, .max_packet = 512 };
        d->bulk_out = (struct bulk_endpoint){ .address = 0x02, .dci = 4, .max_packet = 512 };
        ok = ok && ring_init(x, &d->bulk_in.ring) && ring_init(x, &d->bulk_out.ring);
        for (size_t i = 0; ok && i < MSC_PAGES; i++)
            ok = (d->pages[i] = dma_page(x, &d->pages_phys[i])) != NULL;
        ok = ok && (d->msc_buf = dma_page(x, &d->msc_buf_phys)) != NULL;
        struct usb_storage *s = ok ? kzalloc(sizeof *s) : NULL;
        if (s != NULL) {
            s->x = x;
            s->d = d;
            semaphore_init(&s->wake, 0, "usb disk");
            mutex_init(&s->command_lock, "usb disk command");
            d->storage = s;
            x->test_storage = s;
        }
        ok = ok && s != NULL;
    }
    if (ok) {
        x->dcbaa[1] = d->out_phys;
        x->port_device[1] = d;
        publish_devices(x);
    }
    mutex_unlock(&x->lock);
    return ok ? 0 : -ENOMEM;
}

void xhci_test_fake_set_endpoint(struct xhci *x, uint32_t dci, uint32_t state)
{
    mutex_lock(&x->lock);
    struct usb_device *d = &x->devices[0];
    if (d->used) {
        volatile uint32_t *ep = (volatile uint32_t *)((uint8_t *)d->out_ctx + dci * x->ctx_size);
        ep[0] = (ep[0] & ~7u) | (state & 7);
    }
    mutex_unlock(&x->lock);
}

bool xhci_test_fake_recover(struct xhci *x, uint32_t dci)
{
    mutex_lock(&x->lock);
    struct usb_device *d = &x->devices[0];
    struct ring *r = dci == 1 ? &d->ep0 : dci == d->bulk_out.dci && d->msc ? &d->bulk_out.ring
                   : d->msc ? &d->bulk_in.ring : &d->hid[0].ring;
    bool ok = d->used && recover_endpoint(x, d, dci, r);
    mutex_unlock(&x->lock);
    return ok;
}

uint32_t xhci_test_fake_command(struct xhci *x, uint32_t type)
{
    mutex_lock(&x->lock);
    uint32_t code = command(x, 0, TRB_TYPE(type), NULL);
    mutex_unlock(&x->lock);
    return code;
}

void xhci_test_fake_hid_event(struct xhci *x, uint32_t code)
{
    mutex_lock(&x->lock);
    struct trb ev = {
        .param = 0, .status = code << 24,
        .control = TRB_TYPE(TRB_EV_TRANSFER) | 3u << 16 | 1u << 24,
    };
    handle_event(x, &ev);
    mutex_unlock(&x->lock);
}

void xhci_test_fake_turn(struct xhci *x)
{
    mutex_lock(&x->lock);
    struct trb ev;
    while (!x->gone && next_event(x, &ev))
        handle_event(x, &ev);
    if (!x->gone) {
        recover_hid(x);
        recover_video(x);
        if (!x->failed)
            retire_broken(x);
        if (!controller_check(x) && controller_restart(x))
            publish_devices(x);
    }
    mutex_unlock(&x->lock);
}

void xhci_test_fake_status(struct xhci *x, struct xhci_fake_status *out)
{
    memset(out, 0, sizeof *out);
    mutex_lock(&x->lock);
    const struct usb_device *d = &x->devices[0];
    out->device = d->used;
    out->broken = d->broken;
    out->storage_gone = d->storage != NULL && d->storage->gone;
    out->hid_active = d->used && d->hid_count > 0 && d->hid[0].active;
    out->hid_pending = d->used && d->hid_count > 0 ? d->hid[0].ring.pending : 0;
    out->failed = x->failed;
    out->gone = x->gone;
    out->resets = x->resets;
    out->kept_pages = x->kept_total;
    out->port_failed = x->port_failed[1];
    out->port_resting = x->port_resting[1];
    out->attaches = x->attaches;
    mutex_unlock(&x->lock);
}

void xhci_test_fake_iommu_stop(struct xhci *x)
{
    xhci_iommu_stopped(NULL, IOMMU_STOP_QUARANTINE, x);
}

struct mutex *xhci_test_fake_lock(struct xhci *x)
{
    return &x->lock;
}

void xhci_test_fake_describe(struct xhci *x, struct hwinfo_usb *out)
{
    out->count = 0;
    describe_controller(x, 0, out);
}

void xhci_test_fake_stop(struct xhci *x)
{
    mutex_lock(&x->lock);
    for (size_t i = 0; i < MAX_DEVICES; i++)
        if (x->devices[i].used) {
            video_gone(&x->devices[i], false);
            device_free(x, &x->devices[i]);
        }
    /* A disk's storage structure: msc.c's thread would free it; there is
     * none here. */
    kfree(x->test_storage);
    if (!x->gone)
        wr32(x->op, OP_USBCMD, rd32(x->op, OP_USBCMD) & ~CMD_RUN);
    /* Pretend hardware never writes anything: kept pages go back too. */
    KASSERT(x->kept_count == x->kept_total);
    for (uint32_t i = 0; i < x->kept_count; i++)
        dma_free_coherent(x->kept[i], PAGE_SIZE);
    free_controller_pages(x);
    mutex_unlock(&x->lock);
    kfree(x);
}

/* A camera on port 1, slot 1, attached as attach() would (CAMERAS): its
 * control transfers answered by `answer` (pretend hardware). */
int xhci_test_fake_camera(struct xhci *x, const uint8_t *config, size_t length, uint8_t speed,
                          uint32_t (*answer)(void *context, uint8_t type, uint8_t request,
                                             uint16_t value, uint16_t index, uint8_t *data,
                                             uint16_t length),
                          void *context)
{
    uint8_t *copy = kmalloc(length);
    if (copy == NULL)
        return -ENOMEM;
    memcpy(copy, config, length);
    mutex_lock(&x->lock);
    x->test_control = answer;
    x->test_control_context = context;
    struct usb_device *d = &x->devices[0];
    memset(d, 0, sizeof *d);
    d->used = true;
    d->slot = 1;
    d->port = 1;
    d->speed = speed;
    d->vendor = 0x1234;
    d->product = 0x0005;
    d->last_dci = 1;
    d->out_ctx = dma_page(x, &d->out_phys);
    d->in_ctx = dma_page(x, &d->in_phys);
    d->buf = dma_page(x, &d->buf_phys);
    bool ok = d->out_ctx != NULL && d->in_ctx != NULL && d->buf != NULL &&
              ring_init(x, &d->ep0);
    int err = ok ? 0 : -ENOMEM;
    if (ok) {
        x->dcbaa[1] = d->out_phys;
        x->port_device[1] = d;
        start_video(x, d, copy, length);
        if (d->camera == NULL)
            err = -EINVAL;
        publish_devices(x);
    } else {
        kfree(copy);
    }
    mutex_unlock(&x->lock);
    return err;
}

int xhci_test_fake_iso(struct xhci *x, uint32_t skip, uint32_t code, const void *data,
                       uint32_t bytes)
{
    mutex_lock(&x->lock);
    struct usb_device *d = &x->devices[0];
    struct video_stream *s = &d->stream;
    int err = 0;
    if (!d->used || !s->active) {
        err = -ENOENT;
    } else if (bytes > s->td_bytes) {
        err = -EINVAL;
    } else {
        struct trb ev = {
            .param = 0, .status = code << 24 | (s->td_bytes - bytes),
            .control = TRB_TYPE(TRB_EV_TRANSFER) | (uint32_t)s->dci << 16 | 1u << 24,
        };
        if (skip != UINT32_MAX) {
            uint32_t i = (s->head + skip) % USBV_TDS;
            if (bytes != 0)
                memcpy(s->buf[i], data, bytes);
            ev.param = s->at[i];
        }
        handle_event(x, &ev);
    }
    mutex_unlock(&x->lock);
    return err;
}

int xhci_test_fake_iso_link(struct xhci *x, uint32_t code, bool no_pointer)
{
    mutex_lock(&x->lock);
    struct usb_device *d = &x->devices[0];
    struct video_stream *s = &d->stream;
    int err = 0;
    if (!d->used || !s->active) {
        err = -ENOENT;
    } else {
        struct trb ev = {
            .param = no_pointer ? 0 : s->ring.phys + (RING_TRBS - 1) * sizeof(struct trb),
            .status = code << 24,
            .control = TRB_TYPE(TRB_EV_TRANSFER) | (uint32_t)s->dci << 16 | 1u << 24,
        };
        handle_event(x, &ev);
    }
    mutex_unlock(&x->lock);
    return err;
}

void xhci_test_fake_video(struct xhci *x, struct xhci_fake_video *out)
{
    memset(out, 0, sizeof *out);
    mutex_lock(&x->lock);
    out->ports_off = x->camera_ports_off;
    out->portsc = rd32(x->op, OP_PORTSC(1));
    const struct usb_device *d = &x->devices[0];
    const struct video_stream *s = &d->stream;
    if (d->used) {
        out->camera = d->camera != NULL;
        out->configured = s->configured;
        out->active = s->active;
        out->pending = s->ring.pending;
        out->td_bytes = s->td_bytes;
        out->dci = s->dci;
        out->pages = s->pages;
        out->needs_restart = s->needs_restart;
        if (d->video != NULL) {
            const struct usbv_stats *st = &d->video->stats;
            out->completed = st->completed;
            out->missed = st->missed;
            out->overruns = st->ring_overruns;
            out->transaction = st->transaction;
            out->trb_errors = st->trb_errors;
            out->restarts = st->restarts;
            out->stop_retries = st->stop_retries;
            out->alt0_failures = st->alt0_failures;
            out->bad_trb_control = st->bad_trb[3];
            out->bad_trb_low = st->bad_trb[0];
            out->bad_trb_high = st->bad_trb[1];
            out->bad_slot = st->bad_slot;
            out->silent_halts = st->silent_halts;
            out->streams = st->streams;
        }
        out->endpoint_state = s->dci != 0 ? endpoint_state(x, d, s->dci) : 0;
        out->broken = d->broken;
        if (s->dci != 0) {
            volatile uint32_t *ep = (volatile uint32_t *)((uint8_t *)d->in_ctx +
                                                         (1u + s->dci) * x->ctx_size);
            for (int i = 0; i < 5; i++)
                out->ep[i] = ep[i];
            /* The first queued transfer's TRB, as the controller reads it. */
            if (s->configured) {
                out->trb_control = s->ring.trbs[0].control;
                phys_addr_t at = s->at[s->head];
                if (at >= s->ring.phys && at < s->ring.phys + PAGE_SIZE)
                    out->oldest_control = s->ring.trbs[(at - s->ring.phys) / 16].control;
            }
            out->variant = s->variant;
        }
    }
    mutex_unlock(&x->lock);
}

void xhci_test_fake_break_camera(struct xhci *x)
{
    mutex_lock(&x->lock);
    if (x->devices[0].used)
        x->devices[0].broken = true;
    retire_broken(x);
    publish_devices(x);
    mutex_unlock(&x->lock);
}

int xhci_test_fake_storage_command(struct xhci *x, const uint8_t *cdb, uint8_t cdb_length,
                                   bool in, void *data, uint32_t length, uint32_t *actual)
{
    mutex_lock(&x->lock);
    struct usb_storage *s = x->test_storage;
    mutex_unlock(&x->lock);
    if (s == NULL)
        return -ENODEV;
    return storage_command(s, cdb, cdb_length, in, data, length, actual);
}

uint32_t xhci_test_fake_bulk_in(struct xhci *x, uint32_t length, uint32_t *actual)
{
    *actual = 0;
    if (length == 0 || length > PAGE_SIZE)
        return CC_TIMEOUT;
    mutex_lock(&x->lock);
    struct usb_device *d = &x->devices[0];
    uint32_t code = CC_BROKEN;
    if (d->used && d->msc && d->pages_phys[0] != PHYS_NULL)
        code = bulk(x, d, &d->bulk_in, d->pages_phys, length, actual);
    mutex_unlock(&x->lock);
    return code;
}

uint32_t xhci_test_fake_storage_empty_wakes(struct xhci *x)
{
    mutex_lock(&x->lock);
    struct usb_device *d = &x->devices[0];
    uint32_t n = d->used && d->storage != NULL ? d->storage->empty_wakes : 0;
    mutex_unlock(&x->lock);
    return n;
}

void xhci_test_fake_bulk_timeout(struct xhci *x, uint32_t ms)
{
    mutex_lock(&x->lock);
    x->bulk_timeout_ms = ms;
    mutex_unlock(&x->lock);
}

_Static_assert(CC_TIMEOUT == XHCI_TEST_CC_TIMEOUT && CC_BROKEN == XHCI_TEST_CC_BROKEN &&
               CC_GONE == XHCI_TEST_CC_GONE, "xhci.h's copies of the made-up codes");

uint64_t xhci_test_stale_bulk_events(void)
{
    return __atomic_load_n(&stale_bulk_events, __ATOMIC_RELAXED);
}

void xhci_test_fake_rings(struct xhci *x, uint64_t phys[32])
{
    memset(phys, 0, 32 * sizeof phys[0]);
    mutex_lock(&x->lock);
    const struct usb_device *d = &x->devices[0];
    if (d->used) {
        if (d->ep0.trbs != NULL)
            phys[1] = d->ep0.phys;
        if (d->msc) {
            phys[d->bulk_in.dci & 31] = d->bulk_in.ring.phys;
            phys[d->bulk_out.dci & 31] = d->bulk_out.ring.phys;
        }
        for (size_t i = 0; i < d->hid_count; i++)
            if (d->hid[i].ring.trbs != NULL)
                phys[d->hid[i].dci & 31] = d->hid[i].ring.phys;
        if (d->stream.dci != 0 && d->stream.ring.trbs != NULL)
            phys[d->stream.dci & 31] = d->stream.ring.phys;
    }
    mutex_unlock(&x->lock);
}

void xhci_test_fake_scan(struct xhci *x)
{
    mutex_lock(&x->lock);
    scan_ports(x);
    mutex_unlock(&x->lock);
}

void xhci_test_fake_replug_limits(struct xhci *x, uint32_t max, uint32_t window_ms,
                                  uint32_t quiet_ms)
{
    mutex_lock(&x->lock);
    x->replugs_max = max;
    x->replug_window_ms = window_ms;
    x->replug_quiet_ms = quiet_ms;
    mutex_unlock(&x->lock);
}

void xhci_test_fake_unplug(struct xhci *x)
{
    mutex_lock(&x->lock);
    detach(x, 1);
    publish_devices(x);
    mutex_unlock(&x->lock);
}
