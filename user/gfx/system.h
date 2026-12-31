/*
 * system.h - the gfx library meets Kovalen: memory for surfaces, images
 * from files, and showing a surface on the screen.
 *
 * The rest of gfx is plain computation (it would run on any computer);
 * everything that needs a system call is here, so programs include:
 *
 *     #include <kovalen.h>
 *     #include "gfx/gfx.h"
 *     #include "gfx/system.h"
 *
 * A typical graphical program:
 *
 *     struct gfx_display display;
 *     if (gfx_display_open(&display) < 0) ...        the screen is ours
 *     gfx_fill_rect(&display.frame, ...);            draw into the frame
 *     gfx_damage_add(&display.damage, changed);      note what changed
 *     gfx_display_present(&display);                 show those parts
 *     ...
 *     gfx_display_close(&display);                   give it back
 */
#ifndef GFX_SYSTEM_H
#define GFX_SYSTEM_H

#include "gfx/gfx.h"
#include "gfx/damage.h"

/* --------------------------------------------------------- surfaces -- */

/* A new surface of width x height pixels, all transparent (0), in its own
 * memory (memory_map: page-aligned, returned to the system on free).
 * 0, -EINVAL for a nonsense size, or -ENOMEM. */
int  gfx_surface_alloc(struct gfx_surface *s, int32_t width, int32_t height);
void gfx_surface_free(struct gfx_surface *s);

/* ----------------------------------------------------------- images -- */

/*
 * Load a picture file - BMP, PNG, JPEG or GIF (its first frame), told
 * apart by its contents (gfx/image.h) - into a new surface (free it with
 * gfx_surface_free). A photo is turned upright as its EXIF data says.
 * Returns 0, or a negative error: a file error (-ENOENT, ...) or, for a
 * bad image, -EINVAL (-EFBIG: over the size limits, -ENOMEM); then
 * *detail (if not NULL) says what is wrong ("the file is cut off").
 * Files over 64 MB are refused (-EFBIG).
 */
int gfx_image_load(const char *path, struct gfx_surface *out, const char **detail);

/* Read a whole file (at most `max` bytes, else -EFBIG) into new memory:
 * free *data with memory_unmap. 0 or a negative error (-EISDIR; an empty
 * file is -EINVAL). */
int gfx_file_read_all(const char *path, size_t max, uint8_t **data, size_t *size);

/* Save rectangle r of s as a BMP (alpha: keep transparency, 32-bit;
 * else 24-bit). Replaces the file if it exists, as a safe save
 * (file_save_atomic): on any failure, or a power cut, the old file stays
 * whole. 0 or a negative error. */
int gfx_image_save(const char *path, const struct gfx_surface *s, struct gfx_rect r,
                   bool alpha);

/* ---------------------------------------------------------- display -- */

struct gfx_display {
    int                handle;      /* from display_open                    */
    struct gfx_surface frame;       /* draw here: exactly the screen's size */
    struct gfx_damage  damage;      /* what changed since the last present  */
    uint64_t           presents;    /* statistics                           */
    uint64_t           pixels_presented;
};

/* Own the screen and make a frame for it (filled black, all of it marked
 * as damaged, so the first present shows it). 0 or a negative error:
 * -EPERM (not in the foreground), -EBUSY (another program has it),
 * -ENODEV (no screen), -ENOMEM. */
int gfx_display_open(struct gfx_display *d);
/* The same with DISPLAY_OPEN_* flags (the secure screen). */
int gfx_display_open_flags(struct gfx_display *d, uint32_t flags);

/* Show the damaged parts of the frame and forget the damage. 0, or
 * -EPIPE if the user took the screen back (Ctrl+Alt+Backspace). */
int gfx_display_present(struct gfx_display *d);

/* Give the screen back and free the frame. */
void gfx_display_close(struct gfx_display *d);

#endif
