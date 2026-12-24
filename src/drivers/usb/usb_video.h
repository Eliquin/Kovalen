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
    /* Packets were lost (a missed service interval, a transaction error). */
    void (*lost)(void *context);
    /* The stream can't go on (too many errors, the endpoint could not be
     * recovered): no more payloads come. */
    void (*failed)(void *context, const char *why);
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
/* Stop the endpoint, drop it, SET_INTERFACE(0) (the camera's light goes
 * off). The sink is never called again once this returns. Safe twice and
 * after the device is gone. */
void usbv_stream_stop(struct usbv *v);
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
