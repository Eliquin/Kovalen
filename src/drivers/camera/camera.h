/*
 * camera.h - the camera layer: between the camera drivers (the USB Video
 * Class driver, drivers/usb/uvc.c) and programs (SYS_CAMERA,
 * proc/syscall_camera.c). camera.c says how; abi/camera.h is the
 * contract; docs/CAMERA.md the whole picture.
 *
 * A DRIVER registers each camera it can use (camera_register) with its
 * operations, and unregisters it when it is unplugged or broken. While a
 * program looks, the driver puts pictures into the program's slots
 * through a SINK: camera_sink_write copies a piece of the picture being
 * received straight into its slot, camera_sink_done ends it (good or
 * damaged). The driver calls these from its own context (for USB, the
 * controller's thread with the controller's lock held), between its
 * start() and the return of its stop(): never after.
 */
#ifndef DRIVERS_CAMERA_CAMERA_H
#define DRIVERS_CAMERA_CAMERA_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/camera.h"

struct kobject;
struct process;
struct camera_device;
struct camera_sink;

/* What a driver agreed with its camera (camera_device_ops.negotiate). */
struct camera_mode {
    uint32_t format;                /* one CAMERA_FORMAT_*                    */
    uint32_t width, height;
    uint32_t interval_100ns;
    uint32_t stride;                /* bytes a row (0: MJPEG)                 */
    uint32_t frame_bytes;           /* room one picture needs (a slot)        */
};

struct camera_device_ops {
    /* Agree a mode with the camera for `wish` (probe and commit). May
     * sleep and talk to the device; never called with the layer's lock.
     * 0, or -ENODEV (gone), -EIO (it didn't answer), -ENOSYS (nothing it
     * offers fits the wish). */
    int  (*negotiate)(struct camera_device *dev, const struct camera_config *wish,
                      struct camera_mode *mode);
    /* Start the pictures of the mode just agreed into `sink`. 0 or as
     * above (-EBUSY: the bus has no room for it). */
    int  (*start)(struct camera_device *dev, struct camera_sink *sink);
    /* Stop: the camera is told to stop sending (its light goes off) and
     * the sink is never touched again once this returns. Safe after the
     * device is gone, and twice. */
    void (*stop)(struct camera_device *dev);
    /* The privacy shutter, if the camera reports one: 0 and *closed, or
     * -ENOSYS, -ENODEV, -EIO. May sleep. */
    int  (*shutter)(struct camera_device *dev, bool *closed);
    /* What the device is and offers, for `camera report` (appended to
     * `out`, `size` bytes in all, NUL-terminated). May sleep (it reads
     * the shutter). */
    void (*report)(struct camera_device *dev, char *out, size_t size);
    /* The driver's structure is kept while the layer holds a reference. */
    void (*get)(struct camera_device *dev);
    void (*put)(struct camera_device *dev);
};

struct camera_device {
    const struct camera_device_ops *ops;
    void    *driver;
    char     name[48];              /* "Integrated Camera (04f2:b6dd)"        */
    uint16_t vendor, product;
    bool     usable;                /* it offers a picture we can show    */
    bool     has_shutter;           /* it reports a privacy shutter       */
    char     mode[64];              /* the default mode, for the verdict  */
    /* The layer's (its lock): */
    bool     registered;
    bool     gone;                  /* unplugged or broken: no new stream     */
};

/* A camera a driver can use came, or went (broken: it failed, rather than
 * being unplugged). camera_unregister ends a stream on it at once (its
 * reader sees -EIO); the layer still holds its reference until the
 * stream's handle is closed, and calls stop() then. Both may be called
 * with the driver's locks held: they take the layer's lock, which is
 * never held while a driver operation runs. */
void camera_register(struct camera_device *dev);
void camera_unregister(struct camera_device *dev, bool broken);

/* Pictures into the current stream's slots (see the top). `offset` and
 * `length` stay inside the mode's frame_bytes (checked: a driver bug
 * would otherwise write outside the slot). `good` false: thrown away and
 * counted as damaged. */
void camera_sink_write(struct camera_sink *sink, uint32_t offset, const void *data,
                       uint32_t length);
void camera_sink_done(struct camera_sink *sink, uint32_t bytes, bool good);
/* The driver gave up streaming (the device failed): the stream ends with
 * -EIO, as if the camera were broken. */
void camera_sink_failed(struct camera_sink *sink, const char *why);

/* ---- for SYS_CAMERA (proc/syscall_camera.c) ---- */

/* Who opens: a program, or for the kernel's tests made up (`kernel`). */
struct camera_who {
    int64_t  pid;
    uint32_t uid;
    bool     kernel;
    char     subject[CAMERA_SUBJECT_MAX];
    char     name[40];
    int      subject_error;
};
void camera_who_of(const struct process *p, struct camera_who *out);

/* CAMERA_OPEN: 0 and a kobject (KOBJECT_CAMERA), or -EINVAL, -EACCES
 * (the person's rule or the switch), -ENODEV, -EBUSY (another program
 * has it; a stream that is ending is waited for first, at most 10 s:
 * camera.c, AN OPEN WHILE A STREAM ENDS), -EINTR, -ENOSYS, -EIO,
 * -ENOMEM. */
int     camera_open(const struct camera_who *who, const struct camera_config *config,
                    struct kobject **out);
/* CAMERA_BUFFER: the stream's shared memory (a reference). */
int     camera_buffer(struct kobject *stream, struct kobject **shm);
/* CAMERA_FRAME: 0, -EAGAIN, -ETIMEDOUT, -ECANCELED, -EIO, -EINTR. */
int     camera_frame(struct kobject *stream, uint32_t timeout_ms, struct camera_frame *out);
int     camera_status(struct kobject *stream, struct camera_status *out);
/* Who has the camera now, then who had it within CAMERA_RECENT_MS. */
size_t  camera_list(struct camera_entry *out, size_t max);
/* End program `pid`'s stream: how many (1), or -ESRCH. */
int     camera_stop_pid(int64_t pid);
/* End `uid`'s stream of `subject` (its permission was taken back). */
int     camera_stop_subject(uint32_t uid, const char *subject);
bool    camera_in_use(uint32_t uid, const char *subject);
/* The camera switch (abi/camera.h): off ends a stream at once. Kept in
 * the security store. 0 or -EIO (on, but couldn't be kept: it is on
 * until the machine restarts - said in the log). */
int     camera_set_off(bool off);
bool    camera_is_off(void);
/* CAMERA_INFO's device half (flags, device, ids, streams, user, opened,
 * last). */
void    camera_state(struct camera_info *info);
/* `camera report`: into a kmalloc'd text. 0 or -ENOMEM. */
int     camera_report(char **out, size_t *length);

/* Tests: the cameras registered; forget the switch's file (keep it in
 * memory only) or not. */
unsigned camera_test_devices(void);
void     camera_test_switch_persist(bool persist);
/* Tests: the store's switch reads fail with `err` (0: read it again for
 * real); streams the ender stopped; shutter reads made; the shutter's
 * cached value forgotten. */
void     camera_test_switch_read_fault(int err);
uint64_t camera_test_ender_ended(void);
uint64_t camera_test_shutter_reads(void);
uint64_t camera_test_raced_destroys(void);      /* a STOP met a closing stream */
/* Called at the start of a stream's destroy (no reference left, still
 * current); NULL: none. Tests only. */
void camera_test_set_destroy_hook(void (*hook)(void));
void     camera_test_forget_shutter(void);

#endif
