/*
 * cameraapp.h - Camera: turn the laptop's camera on and off and see its
 * picture (docs/CAMERA.md "The Camera app"; the owner's request of 24
 * December 2026: "an app that can turn on or off my laptop camera. No
 * recording for the moment").
 *
 *   +--------------------------------------------------------------+
 *   |                                                              |
 *   |                  (the live picture, scaled,                  |
 *   |                   its shape kept, centred)                   |
 *   |                                                              |
 *   |--------------------------------------------------------------|
 *   |  ( Turn camera on )   Integrated Camera - 1280x720 YUY2 30 fps |
 *   +--------------------------------------------------------------+
 *
 * THE PIECES
 *   model.c     on, off, asking, the pictures, every refusal's words; it
 *               knows nothing of windows - the camera is reached through
 *               struct cam_io, so selftest.c drives it with a fake camera
 *   convert.c   a picture into pixels: YUY2 and NV12 (BT.601, the range
 *               webcams send), Motion JPEG through the system's JPEG
 *               decoder (user/gfx/jpeg.c, which knows MJPEG's missing
 *               Huffman tables)
 *   view.c      the window (kui): view, update, the picture's painter
 *   selftest.c  `cameraapp --selftest`, with golden pictures
 *
 * THE CAMERA is the kernel's (abi/camera.h): CAMERA_OPEN turns it on (its
 * light too) and the pictures come in shared memory, mapped read-only;
 * CAMERA_FRAME says which slot holds the newest. The app converts that
 * slot straight into its picture surface - one pass, no copy of the raw
 * picture. Closing the handle turns the camera (and its light) off.
 *
 * NO PHOTOS, NO VIDEOS. The app shows the picture and nothing else: it
 * keeps no picture once the next arrives and writes nothing to the disk
 * (PLAN.md K690 for taking photos and videos later).
 *
 * PERMISSION. As the Recorder's: the first time the kernel refuses
 * (-EACCES), the app asks (CAMERA_ASK), the system shows its own window,
 * and the app looks at the answer each second. Refusals show the
 * kernel's rule word for word, with where to change it.
 *
 * AGENTS. Every control is named and the state is honest in the meaning
 * tree (the status line says on, off, asking, or why not). Turning the
 * camera on is the person's alone (KUI_PERSON_ONLY); off is open to
 * agents too (it only takes something away). An agent never sees the
 * picture: the kernel gives an agent no SYS_CAMERA, and the meaning tree
 * carries the picture's name and size, never its pixels.
 */
#ifndef CAMERAAPP_H
#define CAMERAAPP_H

#include "kovalen.h"
#include "kui/kui.h"

#define CAMAPP_TICK_MS      15          /* looks for a picture ~60 times a second */
#define CAMAPP_ASK_LOOK_MS  1000
#define CAMAPP_WIDTH        860
#define CAMAPP_HEIGHT       600

enum {
    MSG_TOGGLE = 1,         /* the big button: on or off                  */
    MSG_TICK,
    MSG_NOTICE_CLOSE,
    MSG_KEYS,
    MSG_CHOICES,
    MSG_CLOSE,
};

enum cam_state { CAM_OFF, CAM_ASKING, CAM_ON };

/* The camera: the kernel's, or the self-test's fake. Each returns what
 * the system call it stands for returns. */
struct cam_io {
    int   (*info)(void *user, struct camera_info *out);
    int   (*open)(void *user, const struct camera_config *config);
    int   (*ask)(void *user);
    /* The stream's pictures, mapped read-only: the address and size, or
     * NULL with *error set. */
    const uint8_t *(*map)(void *user, int stream, size_t *bytes, int *error);
    void  (*unmap)(void *user, const uint8_t *at, size_t bytes);
    int   (*frame)(void *user, int stream, struct camera_frame *out);
    int   (*status)(void *user, int stream, struct camera_status *out);
    void  (*close)(void *user, int stream);
    uint64_t (*now_ms)(void *user);
    void *user;
};

struct camapp {
    struct cam_io io;
    enum cam_state state;
    int      stream;                    /* handle, or -1                   */
    const uint8_t *buffer;              /* the pictures, read-only         */
    size_t   buffer_bytes;
    struct gfx_surface picture;         /* the newest, in pixels           */
    bool     have_picture;
    uint64_t picture_version;           /* the painter's                   */
    uint64_t shown;                     /* pictures shown since on         */
    uint64_t bad;                       /* pictures that couldn't be read  */
    struct camera_status status;        /* the kernel's, at on and each second */
    uint64_t status_next_ms;
    uint64_t ask_next_ms;
    char     device[48];
    char     notice[240];
    bool     notice_error;
    kui_app *app;
    int      timer;
};

/* model.c */
void camapp_init(struct camapp *c, const struct cam_io *io);
void camapp_free(struct camapp *c);
int  camapp_on(struct camapp *c);       /* 0: on or asking; else the notice says why */
void camapp_off(struct camapp *c);
void camapp_tick(struct camapp *c);     /* a new picture? the answer? */
void camapp_status_text(const struct camapp *c, char *out, size_t size);
void camapp_notice(struct camapp *c, bool error, const char *format, ...) PRINTF_FORMAT(3, 4);
extern const struct cam_io camapp_real_io;

/* convert.c: the picture in `data` (as camera_frame describes it) into
 * `out` (made or remade to its size): 0, or -EINVAL for a picture that
 * isn't what it says (too short, a bad JPEG), -ENOMEM. */
int  camapp_convert(const struct camera_frame *f, const uint8_t *data, size_t bytes,
                    struct gfx_surface *out);
/* Where a picture of w x h goes in r: as big as fits, its shape kept,
 * centred. */
struct gfx_rect camapp_fit(int32_t w, int32_t h, struct gfx_rect r);

/* view.c */
void camapp_view(kui_ui *ui, const void *state, void *user);
void camapp_update(kui_app *app, void *state, const struct kui_msg *m, void *user);

/* selftest.c */
int  camapp_selftest(void);

#endif
