/*
 * usb_video.h - what the xHCI driver (xhci.c) offers the USB Video Class
 * driver (uvc.c), and what uvc.c offers back. The camera's driver never
 * touches the controller's rings: it asks for control transfers and for a
 * stream of payloads on one endpoint, and is called back with each one.
 *
 * WHO CALLS WHOM, AND WITH WHICH LOCK
 *  - xhci.c calls uvc_attach / uvc_detach from the controller's thread,
 *    with the controller's lock held. They must not call back into
 *    usbv_* (that lock is not recursive) and must not sleep long.
 *  - uvc.c calls usbv_control / usbv_stream_start / usbv_stream_stop
 *    from a program's thread (a system call), never holding a lock the
 *    controller's thread could want: they take the controller's lock.
 *  - The stream's callbacks (struct usbv_sink) run in the controller's
 *    thread (or whichever thread holds the controller's lock and reads
 *    its event ring), with the controller's lock held, between
 *    usbv_stream_start and the return of usbv_stream_stop.
 *
 * A struct usbv outlives its device: once the device is unplugged or
 * broken, every call answers -ENODEV, and the structure is freed by
 * usbv_release (uvc.c's last reference).
 */
#ifndef DRIVERS_USB_USB_VIDEO_H
#define DRIVERS_USB_USB_VIDEO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

struct usbv;                            /* xhci.c's                         */
struct uvc_camera;                      /* uvc.c's                          */

/* The largest configuration descriptor kept for a camera (some list many
 * formats; one page is not always enough). */
#define USBV_CONFIG_MAX         16384

/* Isochronous transfers in flight on a stream: 64 service intervals (8 ms
 * at high speed with an interval of one microframe). */
#define USBV_TDS                64

/* xHCI's speed numbers (PORTSC): 1 full, 2 low, 3 high, 4 SuperSpeed. */
#define USBV_SPEED_FULL         1
#define USBV_SPEED_LOW          2
#define USBV_SPEED_HIGH         3
#define USBV_SPEED_SUPER        4

struct usbv_sink {
    void *context;
    /* One payload (an isochronous service interval's bytes, possibly 0). */
    void (*payload)(void *context, const uint8_t *data, uint32_t length);
    /* Packets were lost (a missed service interval, a transaction error,
     * the endpoint started again after a halt). */
    void (*lost)(void *context);
    /* The stream can't go on (too many errors, the endpoint could not be
     * recovered): no more payloads come. `refused`: the controller
     * refused its transfers with TRB Errors (every Isoch TRB form) and
     * none ever succeeded - the setting itself is in question (K715). */
    void (*failed)(void *context, const char *why, bool refused);
};

struct usbv_stream_params {
    uint8_t  interface;                 /* the streaming interface          */
    uint8_t  alt;                       /* its alternate setting            */
    uint8_t  ep_address;                /* the isochronous IN endpoint      */
    uint16_t max_packet;                /* wMaxPacketSize as it is          */
    uint8_t  interval;                  /* bInterval                        */
    uint8_t  ss_burst, ss_mult;         /* SuperSpeed companion             */
    uint32_t bytes_per_interval;        /* uvc_alt_bytes                    */
};

/*
 * What a stream met, for `camera report` (the owner's next test on the
 * hardware tells us what the controller and camera really do). Counters
 * start again at each usbv_stream_start and are kept after the stream
 * ends, until the next start. The xHCI completion codes are named as in
 * xHCI 1.2 table 6-90.
 */
struct usbv_stats {
    uint64_t streams;                   /* started since the camera came   */
    uint64_t completed;                 /* service intervals delivered     */
    uint64_t missed;                    /* Missed Service (23)             */
    uint64_t transaction;               /* USB Transaction Error (4)       */
    uint64_t babble;                    /* Babble Detected (3)             */
    uint64_t data_buffer;               /* Data Buffer Error (2)           */
    uint64_t isoch_overrun;             /* Isoch Buffer Overrun (31)       */
    uint64_t bandwidth_overrun;         /* Bandwidth Overrun (18)          */
    uint64_t ring_overruns;             /* Ring Overrun/Underrun (15, 14)  */
    uint64_t unreported;                /* transfers that got no event     */
    uint64_t trb_errors;                /* TRB Error (5): a TRB refused    */
    uint64_t other_errors;              /* any other code                  */
    uint32_t last_error_code;           /* the last code that was no success */
    uint32_t restarts;                  /* the endpoint halted, started again */
    bool     have_bad_trb;              /* the first TRB the controller refused: */
    uint32_t bad_trb[4];                /* its four dwords; the address in
                                           dwords 0-1 as its page offset only */
    uint32_t bad_slot;                  /* its slot in the ring (255: the Link
                                           TRB), UINT32_MAX: not in the ring */
    uint32_t silent_halts;              /* found halted with no event      */
    uint32_t bad_state;                 /* the endpoint's state just then  */
    uint32_t bad_event[2];              /* the error event's dwords 2 and 3
                                           (code and length; slot, endpoint) */
    uint32_t bad_ep_ctx[3];             /* the endpoint's output context,
                                           dwords 0, 1 and 4 (no addresses) */
    uint32_t variant;                   /* the Isoch TRB form in use (K715) */
    uint32_t stop_retries;              /* Stop said "context state" while it ran */
    uint32_t alt0_failures;             /* SET_INTERFACE 0 not done        */
    uint32_t alt0_code;                 /* ...its last code                */
    char     ended[72];                 /* why it ended on its own, or ""  */
};

/* 0, or -ENODEV (unplugged, broken), -EPIPE (the device refused: a
 * STALL), -EIO (another error or no answer), -EINVAL. `data` holds
 * `length` bytes (at most 4096). An IN answer shorter than asked reads
 * as zeros past its end (the buffer is cleared first). */
int  usbv_control(struct usbv *v, uint8_t type, uint8_t request, uint16_t value,
                  uint16_t index, void *data, uint16_t length);
/* SET_INTERFACE(alt), configure the endpoint, queue USBV_TDS transfers.
 * 0, -ENODEV, -EIO, -ENOMEM, -EBUSY (the controller has no bus time for
 * it: Bandwidth Error), -ENOSYS (more than one page a service interval,
 * PLAN.md K692). */
int  usbv_stream_start(struct usbv *v, const struct usbv_stream_params *p,
                       const struct usbv_sink *sink);
/* Make sure the endpoint is stopped, drop it, then SET_INTERFACE(0) (the
 * camera's light goes off). The sink is never called again once this
 * returns. The stream's ring and buffers are never freed here: they stay
 * with the device until its slot is disabled (xhci.c, STREAM PAGES).
 * Safe twice and after the device is gone. */
void usbv_stream_stop(struct usbv *v);
/* A copy of the stream's counters (zeros if no stream ever ran). */
void usbv_stream_stats(struct usbv *v, struct usbv_stats *out);
/* The speed the device runs at, and whether it is still there. */
uint8_t usbv_speed(const struct usbv *v);
/* uvc.c's last reference: frees the structure (the device must be gone
 * or never given to uvc_attach). */
void usbv_release(struct usbv *v);

/* uvc.c: a device with a video function came. `config` (`length` bytes)
 * is the device's configuration descriptor, copied: uvc.c keeps it.
 * Returns its camera (which owns v from now on) or NULL (v stays the
 * caller's). Controller's lock held. */
struct uvc_camera *uvc_attach(struct usbv *v, uint8_t *config, size_t length, uint8_t speed,
                              uint16_t vendor, uint16_t product, uint8_t port);
/* ...and went (`broken`: it failed rather than being unplugged). Its
 * stream is told at once; uvc.c lets go of v when its last user does.
 * Controller's lock held. */
void uvc_detach(struct uvc_camera *camera, bool broken);

#endif
