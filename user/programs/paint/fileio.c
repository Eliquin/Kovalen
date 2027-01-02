/*
 * fileio.c - opening and saving pictures, and the clipboard.
 *
 * FORMATS: Paint OPENS every picture the gfx library reads (gfx/image.h:
 * BMP of every kind, PNG, JPEG - turned upright as its camera data says -
 * and the first frame of a GIF) and SAVES BMP or PNG, chosen by the file
 * name's extension (picture_format_of): BMP 24-bit (32-bit when the file
 * it came from had 32), or PNG - 8 bits a colour, no alpha (Paint's
 * pictures are opaque: paint.h "THE PICTURE"), compressed by miniz
 * through png_write_xrgb (user/include/png_write.h, the writer Snip uses
 * too). JPEG and GIF are not saved: Kovalen has no encoder for them. A
 * picture opened from one is saved as a new file (main.c turns Save into
 * Save as for it).
 *
 * OPENING reads the whole file into memory, asks the library for the
 * picture's size, checks it against Paint's limits BEFORE making the
 * picture, then decodes. A file can contain anything: every failure ends
 * with the old picture untouched and a sentence saying why.
 *
 * SAVING is safe, like Notepad's (the C library's file_save):
 *   1. write the new file under a temporary name next to the target,
 *   2. sync it,
 *   3. put it in the old file's place in one step (file_replace).
 * A full disk, a removed disk or any other failure deletes the new file:
 * the old file is never lost or left half-written, and a power cut
 * leaves the whole old picture or the whole new one. The BMP is written
 * row by row through a 64 KiB buffer, so saving a 4000 x 3000 picture
 * needs no 36 MB copy of it. The PNG is made in memory first (miniz
 * compresses the whole picture at once: an RGB copy, 3 bytes a pixel,
 * plus the compressed file), then written; no memory for that is an
 * error like any other, and the old file stays.
 */
#include "paint.h"
#include "png_write.h"

int paint_save_fail_step;
enum gfx_image_format paint_last_format;

/* --------------------------------------------------------- messages -- */

const char *paint_error_text(int error)
{
    switch (error) {
    case -ENOENT:       return "The file or its folder doesn't exist.";
    case -EACCES:
    case -EPERM:        return "You don't have permission to do that.";
    case -ENOSPC:       return "The disk is full.";
    case -EROFS:        return "The disk is read-only.";
    case -EISDIR:       return "That is a folder, not a file.";
    case -ENOTDIR:      return "A part of the path is not a folder.";
    case -ENAMETOOLONG: return "The name is too long.";
    case -EFBIG:        return "The picture is too large.";
    case -ENOMEM:       return "There is not enough memory.";
    case -EIO:          return "The disk reported an error.";
    case -EINVAL:       return "The name is not valid.";
    case -ENODEV:       return "The disk is not there any more.";
    default:            return error_name(error);
    }
}

const char *path_base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* ---------------------------------------------------------- opening -- */

static void too_large(char *detail, size_t size, const char *name, int64_t w, int64_t h)
{
    snprintf(detail, size,
             "%s is too large to edit (%ld x %ld pixels). Paint edits pictures of up to "
             "%d pixels on a side and %u million pixels in all.",
             name, (long)w, (long)h, PAINT_MAX_SIDE, PAINT_MAX_PIXELS / (1024 * 1024));
}

/* The decoder's pixels come from Paint's own allocator (which the
 * self-test can make fail), for a picture of the size gfx_image_info
 * gave. */
struct picture_memory {
    int32_t width, height;
    struct gfx_surface surface;
};

static void *picture_pixels(void *context, size_t bytes)
{
    struct picture_memory *m = context;
    if (bytes != (size_t)m->width * (size_t)m->height * 4 || m->surface.pixels != NULL ||
        paint_surface_alloc(&m->surface, m->width, m->height) < 0)
        return NULL;
    return m->surface.pixels;
}

int picture_load(const char *path, struct gfx_surface *out, int *bits, uint64_t *file_size,
                 char *detail, size_t detail_size)
{
    detail[0] = '\0';
    struct file_info info;
    int err = file_stat(path, &info);
    if (err == 0 && info.type == FILE_TYPE_DIR)
        err = -EISDIR;
    int handle = err == 0 ? file_open(path, FILE_READ) : err;
    if (handle < 0) {
        snprintf(detail, detail_size, "Paint can't open %s. %s", path_base_name(path),
                 paint_error_text(handle));
        return handle;
    }
    err = picture_load_handle(handle, path_base_name(path), out, bits, file_size, detail,
                              detail_size);
    handle_close(handle);
    return err;
}

int picture_load_handle(int handle, const char *name, struct gfx_surface *out, int *bits,
                        uint64_t *file_size, char *detail, size_t detail_size)
{
    detail[0] = '\0';
    struct file_info info;
    int err = file_fstat(handle, &info);
    if (err == 0 && info.type == FILE_TYPE_DIR)
        err = -EISDIR;
    if (err < 0) {
        snprintf(detail, detail_size, "Paint can't open %s. %s", name, paint_error_text(err));
        return err;
    }
    if (info.size > PAINT_MAX_FILE) {
        snprintf(detail, detail_size, "%s is too large to open (%lu MB).", name,
                 (unsigned long)(info.size >> 20));
        return -EFBIG;
    }
    if (info.size == 0) {
        snprintf(detail, detail_size, "Paint can't open %s: the file is empty.", name);
        return -EINVAL;
    }

    /* The whole file into memory (memory_map: returned to the system
     * at once when done, however big). */
    size_t size = (size_t)info.size;
    void *data = memory_map(size, &err);
    if (data == NULL) {
        snprintf(detail, detail_size, "Paint can't open %s. %s", name,
                 paint_error_text(-ENOMEM));
        return -ENOMEM;
    }
    err = 0;
    size_t got = 0;
    while (got < size) {
        long n = file_read(handle, (char *)data + got, size - got);
        if (n < 0) {
            err = (int)n;
            break;
        }
        if (n == 0)
            break;                          /* it got shorter meanwhile */
        got += (size_t)n;
    }
    if (err < 0) {
        memory_unmap(data);
        snprintf(detail, detail_size, "Paint can't read %s. %s", name, paint_error_text(err));
        return err;
    }

    struct gfx_image_info img;
    int image_err = gfx_image_info(data, got, &img);
    if ((image_err == GFX_IMAGE_OK || image_err == GFX_IMAGE_TOO_LARGE) &&
        image_size_ok(img.width, img.height) < 0) {
        memory_unmap(data);
        too_large(detail, detail_size, name, img.width, img.height);
        return -EFBIG;
    }
    struct picture_memory memory = { .width = img.width, .height = img.height };
    struct gfx_surface picture;
    memset(&picture, 0, sizeof picture);
    if (image_err == GFX_IMAGE_OK) {
        struct gfx_decode_options options = {
            .alloc_pixels = picture_pixels, .alloc_context = &memory,
        };
        image_err = gfx_image_decode(data, got, &options, &picture, &img);
    }
    /* What the file says it is (even when its headers are cut short). */
    const char *kind = gfx_image_format_name(gfx_image_sniff(data, got));
    memory_unmap(data);
    if (image_err != GFX_IMAGE_OK) {
        gfx_surface_free(&memory.surface);
        if (image_err == GFX_IMAGE_UNKNOWN)
            snprintf(detail, detail_size,
                     "Paint can't open %s: it is not a picture Kovalen can read. Paint opens "
                     "BMP, PNG, JPEG and GIF pictures.", name);
        else if (image_err == GFX_IMAGE_NO_MEMORY)
            snprintf(detail, detail_size,
                     "There is not enough memory to open %s (%ld x %ld pixels).", name,
                     (long)img.width, (long)img.height);
        else if (image_err == GFX_IMAGE_TOO_LARGE)
            snprintf(detail, detail_size, "%s is too large to open.", name);
        else
            snprintf(detail, detail_size, "Paint can't open %s (a %s picture): %s.", name,
                     kind, gfx_image_error_name(image_err));
        return image_err == GFX_IMAGE_TOO_LARGE ? -EFBIG
             : image_err == GFX_IMAGE_NO_MEMORY ? -ENOMEM : -EINVAL;
    }
    image_flatten(&picture);
    *out = picture;
    /* A BMP's own bits per pixel (1, 4, 8, 16, 24, 32: main.c says when
     * saving makes a small one 24-bit); other formats: 24, or 32 with
     * transparency. */
    *bits = img.format == GFX_FORMAT_BMP ? (img.bit_depth > 0 ? img.bit_depth : 24)
                                         : (img.has_alpha ? 32 : 24);
    *file_size = info.size;
    paint_last_format = img.format;
    return 0;
}

/* ----------------------------------------------------------- saving -- */

/* Does `name` end in ".ext" (any case)? */
static bool ends_with_extension(const char *name, const char *ext)
{
    size_t n = strlen(name), e = strlen(ext);
    if (n < e + 2 || name[n - e - 1] != '.')
        return false;
    for (size_t i = 0; i < e; i++)
        if (((uint8_t)name[n - e + i] | 0x20) != (uint8_t)ext[i])
            return false;
    return true;
}

enum picture_format picture_format_of(const char *path)
{
    const char *base = path_base_name(path);
    if (ends_with_extension(base, "bmp"))
        return PICTURE_BMP;
    if (ends_with_extension(base, "png"))
        return PICTURE_PNG;
    return PICTURE_UNSAVED;
}

uint64_t picture_file_size(int32_t width, int32_t height, int bits)
{
    uint64_t row = ((uint64_t)width * (bits == 32 ? 4 : 3) + 3) & ~3ull;
    return 54 + row * (uint64_t)height;
}

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

static int write_all(int handle, const void *data, size_t length)
{
    const char *p = data;
    while (length > 0) {
        long n = file_write(handle, p, length);
        if (n < 0)
            return (int)n;
        if (n == 0)
            return -EIO;                    /* no progress: don't loop forever */
        p += n;
        length -= (size_t)n;
    }
    return 0;
}

/*
 * The BMP: the 14-byte file header, the 40-byte BITMAPINFOHEADER (no
 * colour table, no compression), then the rows from the BOTTOM up (BMP's
 * usual order), each blue-green-red(-alpha) and padded to 4 bytes.
 */
static int write_bmp(int handle, const struct gfx_surface *img, int bits)
{
    static uint8_t buffer[64 * 1024];
    int32_t w = img->width, h = img->height;
    uint32_t bytes_pp = bits == 32 ? 4 : 3;
    uint32_t row_bytes = ((uint32_t)w * bytes_pp + 3) & ~3u;
    uint64_t total = picture_file_size(w, h, bits);
    uint8_t header[54];
    memset(header, 0, sizeof header);
    header[0] = 'B';
    header[1] = 'M';
    put32(header + 2, total > UINT32_MAX ? 0 : (uint32_t)total);
    put32(header + 10, 54);                 /* where the pixels start      */
    put32(header + 14, 40);                 /* BITMAPINFOHEADER            */
    put32(header + 18, (uint32_t)w);
    put32(header + 22, (uint32_t)h);        /* positive: bottom-up         */
    put16(header + 26, 1);                  /* planes                      */
    put16(header + 28, (uint16_t)bits);
    put32(header + 34, (uint32_t)((uint64_t)row_bytes * h));
    put32(header + 38, 3780);               /* 96 dots per inch, in metres */
    put32(header + 42, 3780);
    int err = write_all(handle, header, sizeof header);

    size_t used = 0;
    for (int32_t y = h - 1; y >= 0 && err == 0; y--) {
        if (used + row_bytes > sizeof buffer || row_bytes > sizeof buffer) {
            err = write_all(handle, buffer, used);
            used = 0;
        }
        /* A row wider than the buffer (over 21,000 pixels) can't happen:
         * PAINT_MAX_SIDE keeps rows under 32 KiB. */
        const uint32_t *src = img->pixels + (size_t)y * img->stride;
        uint8_t *p = buffer + used;
        for (int32_t x = 0; x < w; x++) {
            uint32_t c = src[x];
            *p++ = (uint8_t)c;
            *p++ = (uint8_t)(c >> 8);
            *p++ = (uint8_t)(c >> 16);
            if (bytes_pp == 4)
                *p++ = 0xFF;
        }
        while ((uint32_t)(p - (buffer + used)) < row_bytes)
            *p++ = 0;
        used += row_bytes;
        /* Self-test: "the disk filled up half-way". */
        if (paint_save_fail_step == 1 && y == h / 2)
            err = -ENOSPC;
    }
    if (err == 0 && used > 0)
        err = write_all(handle, buffer, used);
    return err;
}

/*
 * The PNG: made whole in memory by png_write_xrgb (miniz), then written.
 * *written gets its size. The sides are within PNG_WRITE_SIDE_MAX
 * (PAINT_MAX_SIDE is smaller), so NULL means no memory.
 */
static int write_png(int handle, const struct gfx_surface *img, uint64_t *written)
{
    size_t size = 0;
    void *png = png_write_xrgb(img->pixels, img->width, img->height, img->stride, &size);
    if (png == NULL)
        return -ENOMEM;
    int err;
    if (paint_save_fail_step == 1) {
        /* Self-test: "the disk filled up half-way". */
        err = write_all(handle, png, size / 2);
        if (err == 0)
            err = -ENOSPC;
    } else {
        err = write_all(handle, png, size);
    }
    free(png);
    if (err == 0)
        *written = size;
    return err;
}

int picture_write(int handle, const struct gfx_surface *img, enum picture_format format,
                  int bits, uint64_t *written)
{
    uint64_t size = 0;
    int err;
    if (format == PICTURE_PNG) {
        err = write_png(handle, img, &size);
    } else if (format == PICTURE_BMP) {
        err = write_bmp(handle, img, bits == 32 ? 32 : 24);
        size = picture_file_size(img->width, img->height, bits == 32 ? 32 : 24);
    } else {
        err = -EINVAL;
    }
    if (written != NULL)
        *written = err == 0 ? size : 0;
    return err;
}

int picture_save(const struct gfx_surface *img, const char *path, int bits, uint64_t *written,
                 char *detail, size_t detail_size)
{
    detail[0] = '\0';
    if (written != NULL)
        *written = 0;
    const char *name = path_base_name(path);
    int err = path[0] == '\0' || name[0] == '\0' ? -EINVAL : 0;
    enum picture_format format = picture_format_of(path);
    if (err == 0 && format == PICTURE_UNSAVED) {
        snprintf(detail, detail_size, "Paint can't save %s. %s", name, PAINT_SAVE_FORMATS);
        return -EINVAL;
    }

    /* 1. The new picture into a new file next to the old one (the library
     * refuses a folder and a read-only file). */
    struct file_save save;
    if (err == 0)
        err = file_save_begin(&save, path);
    if (err == -EACCES)
        err = -EPERM;
    if (err < 0) {
        snprintf(detail, detail_size, "Paint can't save %s. %s", name, paint_error_text(err));
        return err;
    }
    bool replacing = save.replacing;
    uint64_t size = 0;
    err = picture_write(save.handle, img, format, bits, &size);
    if (err < 0) {
        file_save_abort(&save);
        snprintf(detail, detail_size, "Paint can't save %s. %s %s", name,
                 paint_error_text(err), replacing ? "The file was not changed." : "");
        return err;
    }
    /* 2. On the disk before any name changes (else a power cut could
     * leave the picture's name over a short or empty file), then 3. in
     * the old file's place in one step a power cut can't leave half done.
     * Any failure: the new file goes, the old one is untouched. */
    file_save_fail_step = paint_save_fail_step == 2 ? FILE_SAVE_FAIL_SYNC
                        : paint_save_fail_step == 3 ? FILE_SAVE_FAIL_REPLACE : 0;
    err = file_save_commit(&save);
    file_save_fail_step = 0;
    if (err < 0) {
        snprintf(detail, detail_size, "Paint can't save %s. %s %s", name,
                 paint_error_text(err), replacing ? "The file was not changed." : "");
        return err;
    }
    if (written != NULL)
        *written = size;
    return 0;
}

/* -------------------------------------------------------- clipboard -- */

int clipboard_put_picture(const struct gfx_surface *img)
{
    size_t size = gfx_bmp_encoded_size(img->width, img->height, false);
    if (size == 0 || size > CLIPBOARD_ITEM_LIMIT)
        return -EFBIG;
    void *bmp = paint_malloc(size);
    if (bmp == NULL)
        return -ENOMEM;
    int64_t n = gfx_bmp_encode(img, gfx_surface_rect(img), false, bmp, size);
    int err = n < 0 ? -EINVAL : clipboard_put_image(bmp, (size_t)n);
    free(bmp);
    return err;
}

int clipboard_get_picture(struct gfx_surface *out)
{
    size_t size = 0;
    int err = 0;
    void *bmp = clipboard_get_image(&size, &err);
    if (bmp == NULL)
        return err < 0 ? err : -ENOENT;
    struct gfx_bmp_info info;
    if (gfx_bmp_info(bmp, size, &info) != GFX_BMP_OK) {
        free(bmp);
        return -EINVAL;
    }
    err = image_size_ok(info.width, info.height);
    if (err == 0)
        err = paint_surface_alloc(out, info.width, info.height);
    if (err == 0 && gfx_bmp_decode(bmp, size, out) != GFX_BMP_OK) {
        gfx_surface_free(out);
        err = -EINVAL;
    }
    free(bmp);
    if (err == 0)
        image_flatten(out);
    return err;
}
