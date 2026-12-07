/*
 * system.c - surfaces in memory, image files, the display. See system.h.
 */
#include <kovalen.h>
#include "gfx/system.h"
#include "gfx/bmp.h"
#include "gfx/image.h"

/* The largest image file gfx_image_load reads. */
#define IMAGE_FILE_MAX (64u * 1024 * 1024)

/* ------------------------------------------------------------ surfaces -- */

int gfx_surface_alloc(struct gfx_surface *s, int32_t width, int32_t height)
{
    struct gfx_surface empty = { 0 };
    *s = empty;
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384)
        return -EINVAL;
    size_t bytes = (size_t)width * (size_t)height * 4;
    int error = 0;
    /* memory_map gives zeroed memory: every pixel starts transparent. */
    uint32_t *pixels = memory_map(bytes, &error);
    if (pixels == NULL)
        return error < 0 ? error : -ENOMEM;
    if (!gfx_surface_init(s, pixels, width, height, width)) {
        memory_unmap(pixels);
        *s = empty;
        return -EINVAL;
    }
    return 0;
}

void gfx_surface_free(struct gfx_surface *s)
{
    if (s->pixels != NULL)
        memory_unmap(s->pixels);
    struct gfx_surface empty = { 0 };
    *s = empty;
}

/* ------------------------------------------------- the decoders' memory -- */

/* What gfx/image.h asks the program for: working memory from malloc
 * (it hands big blocks back to the system as soon as they are freed),
 * and pixels from memory_map (zeroed, and freed by gfx_surface_free
 * too). */
void *gfx_mem_alloc(size_t bytes)
{
    return malloc(bytes);
}

void gfx_mem_free(void *p)
{
    free(p);
}

void *gfx_pixels_alloc(size_t bytes)
{
    return memory_map(bytes, NULL);
}

void gfx_pixels_free(void *p)
{
    memory_unmap(p);
}

/* -------------------------------------------------------------- images -- */

/* Read a whole file into new memory (memory_map). */
int gfx_file_read_all(const char *path, size_t max, uint8_t **data, size_t *size)
{
    int handle = file_open(path, FILE_READ);
    if (handle < 0)
        return handle;
    struct file_info info;
    int result = file_fstat(handle, &info);
    if (result == 0 && info.type != FILE_TYPE_FILE)
        result = -EISDIR;
    if (result == 0 && info.size > max)
        result = -EFBIG;
    if (result == 0 && info.size == 0)
        result = -EINVAL;
    uint8_t *buffer = NULL;
    if (result == 0) {
        int error = 0;
        buffer = memory_map((size_t)info.size, &error);
        if (buffer == NULL)
            result = error < 0 ? error : -ENOMEM;
    }
    size_t done = 0;
    while (result == 0 && done < info.size) {
        long n = file_read(handle, buffer + done, (size_t)info.size - done);
        if (n < 0)
            result = (int)n;
        else if (n == 0)
            break;                      /* the file shrank: use what we got */
        else
            done += (size_t)n;
    }
    handle_close(handle);
    if (result < 0) {
        if (buffer != NULL)
            memory_unmap(buffer);
        return result;
    }
    *data = buffer;
    *size = done;
    return 0;
}

int gfx_image_load(const char *path, struct gfx_surface *out, const char **detail)
{
    struct gfx_surface empty = { 0 };
    *out = empty;
    if (detail != NULL)
        *detail = NULL;
    uint8_t *data;
    size_t size;
    int result = gfx_file_read_all(path, IMAGE_FILE_MAX, &data, &size);
    if (result < 0)
        return result;
    int image_error = gfx_image_decode(data, size, NULL, out, NULL);
    memory_unmap(data);
    if (image_error < 0) {
        if (detail != NULL)
            *detail = gfx_image_error_name(image_error);
        return image_error == GFX_IMAGE_TOO_LARGE ? -EFBIG
             : image_error == GFX_IMAGE_NO_MEMORY ? -ENOMEM : -EINVAL;
    }
    return 0;
}

int gfx_image_save(const char *path, const struct gfx_surface *s, struct gfx_rect r,
                   bool alpha)
{
    r = gfx_rect_intersect(r, gfx_surface_rect(s));
    size_t size = gfx_bmp_encoded_size(r.w, r.h, alpha);
    if (gfx_rect_empty(r) || size == 0)
        return -EINVAL;
    int error = 0;
    uint8_t *data = memory_map(size, &error);
    if (data == NULL)
        return error < 0 ? error : -ENOMEM;
    int64_t length = gfx_bmp_encode(s, r, alpha, data, size);
    int result = length < 0 ? -EINVAL : 0;
    if (result == 0) {
        int handle = file_open(path, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
        if (handle < 0) {
            result = handle;
        } else {
            size_t done = 0;
            while (result == 0 && done < (size_t)length) {
                long n = file_write(handle, data + done, (size_t)length - done);
                if (n < 0)
                    result = (int)n;
                else if (n == 0)
                    result = -ENOSPC;
                else
                    done += (size_t)n;
            }
            int closed = handle_close(handle);
            if (result == 0 && closed < 0)
                result = closed;
        }
    }
    memory_unmap(data);
    return result;
}

/* ------------------------------------------------------------- display -- */

int gfx_display_open(struct gfx_display *d)
{
    return gfx_display_open_flags(d, 0);
}

int gfx_display_open_flags(struct gfx_display *d, uint32_t flags)
{
    struct display_info info;
    d->handle = -1;
    d->presents = 0;
    d->pixels_presented = 0;
    int result = display_info(&info);
    if (result < 0)
        return result;
    if (info.format != DISPLAY_FORMAT_XRGB8888)
        return -ENODEV;
    /* The frame first: if memory is short, we never take the screen. */
    result = gfx_surface_alloc(&d->frame, (int32_t)info.width, (int32_t)info.height);
    if (result < 0)
        return result;
    gfx_clear(&d->frame, gfx_rgb(0, 0, 0));
    int handle = display_open_flags(flags, &info);
    if (handle < 0) {
        gfx_surface_free(&d->frame);
        return handle;
    }
    d->handle = handle;
    gfx_damage_init(&d->damage, gfx_surface_rect(&d->frame));
    gfx_damage_all(&d->damage);
    return 0;
}

int gfx_display_present(struct gfx_display *d)
{
    if (d->handle < 0)
        return -EBADF;
    if (gfx_damage_empty(&d->damage))
        return 0;
    struct display_frame frame = {
        .pixels = d->frame.pixels,
        .width = (uint32_t)d->frame.width,
        .height = (uint32_t)d->frame.height,
        .stride = (uint32_t)d->frame.stride,
    };
    /* struct gfx_rect and struct display_rect have the same layout, but
     * copy field by field rather than rely on it. */
    struct display_rect rects[GFX_DAMAGE_MAX];
    for (uint32_t i = 0; i < d->damage.count; i++) {
        rects[i].x = d->damage.rects[i].x;
        rects[i].y = d->damage.rects[i].y;
        rects[i].w = d->damage.rects[i].w;
        rects[i].h = d->damage.rects[i].h;
    }
    int result = display_present(d->handle, &frame, rects, d->damage.count);
    if (result == 0) {
        d->presents++;
        d->pixels_presented += gfx_damage_area(&d->damage);
    }
    gfx_damage_clear(&d->damage);
    return result;
}

void gfx_display_close(struct gfx_display *d)
{
    if (d->handle >= 0)
        handle_close(d->handle);
    d->handle = -1;
    gfx_surface_free(&d->frame);
}
